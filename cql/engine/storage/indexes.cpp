module;
#include <coroutine>
#include <cstring>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.storage.indexes;

import plexdb.btree;
import plexdb.btree.types;
import plexdb.os;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;
import plexdb.dynamic.containers;

import cql.column_types;
import cql.engine.storage.io;
import cql.engine.storage.key;
import cql.engine.storage.partition_tree;
import cql.engine.storage.rows;
import cql.language.types;

using namespace cql::column_types;

namespace cql::engine {
    // @note Each entry encodes one (element, pk, ck) tuple. For map indexes
    // the key half determines the element identity; for Entries kind we also
    // need the value bytes to form a unique entry per pair.
    struct CollectionIndexEntry {
        NestedColumnValue key;       // element (List/Set) or map key
        NestedColumnValue map_value; // map value (Entries/Values-on-map only)
        bool              has_map_value = false;
    };

    static DynamicArray<CollectionIndexEntry> enumerate_collection_entries(const ColumnValue& cv) {
        DynamicArray<CollectionIndexEntry> out;
        visit(cv, [&](const auto& v) {
            using T = Decay<decltype(v)>;
            if constexpr (SameAs<T, DynamicArray<NestedColumnValue>>) {
                for (const auto& e : v) {
                    push_back(out, CollectionIndexEntry{e, NestedColumnValue{}, false});
                }
            } else if constexpr (SameAs<T, DynamicTaggedSet<NestedColumnValue>>) {
                for (auto it = v.begin(); it != v.end(); ++it) {
                    push_back(out, CollectionIndexEntry{*it, NestedColumnValue{}, false});
                }
            } else if constexpr (SameAs<T, DynamicTaggedMap<NestedColumnValue, NestedColumnValue>>) {
                for (auto it = v.begin(); it != v.end(); ++it) {
                    push_back(out, CollectionIndexEntry{(*it).first, (*it).second, true});
                }
            }
        });
        return out;
    }

    static bool collection_entry_equal(const CollectionIndexEntry& a, const CollectionIndexEntry& b, schema::IndexKind kind) {
        switch (kind) {
            case schema::IndexKind::Values:
                if (a.has_map_value) {
                    return a.map_value == b.map_value;
                }
                return a.key == b.key;
            case schema::IndexKind::Keys:
                return a.key == b.key;
            case schema::IndexKind::Entries:
                return a.key == b.key && a.map_value == b.map_value;
            case schema::IndexKind::Full:
                return a.key == b.key && a.map_value == b.map_value;
        }
        return false;
    }

    static DynamicArray<U8> encode_collection_index_prefix(const CollectionIndexEntry& e, schema::IndexKind kind, const type::Type& col_type) {
        switch (kind) {
            case schema::IndexKind::Values: {
                if (type_matches_tag<type::List>(col_type.value)) {
                    return key::encode_index_prefix(e.key.value, get<type::List>(col_type.value).element);
                }
                if (type_matches_tag<type::Vector>(col_type.value)) {
                    return key::encode_index_prefix(e.key.value, get<type::Vector>(col_type.value).element);
                }
                if (type_matches_tag<type::Set>(col_type.value)) {
                    return key::encode_index_prefix(e.key.value, get<type::Set>(col_type.value).key);
                }
                // Map<K,V>: index the value half.
                return key::encode_index_prefix(e.map_value.value, get<type::Map>(col_type.value).value);
            }
            case schema::IndexKind::Keys: {
                return key::encode_index_prefix(e.key.value, get<type::Map>(col_type.value).key);
            }
            case schema::IndexKind::Entries: {
                const auto&      m       = get<type::Map>(col_type.value);
                DynamicArray<U8> out     = key::encode_index_prefix(e.key.value, m.key);
                DynamicArray<U8> val_buf = key::encode_index_prefix(e.map_value.value, m.value);
                for (U64 i = 0; i < val_buf.length; i++) {
                    push_back(out, val_buf[i]);
                }
                return out;
            }
            case schema::IndexKind::Full:
                return {};
        }
        return {};
    }

    // @note an empty value has no index key, as its indexed-value prefix would have no bytes; a
    // lookup of one scans instead
    static bool indexable(const ColumnValue& v) {
        return !type_matches_tag<Null>(v) && !type_matches_tag<Empty>(v);
    }

    static U64 index_key_length(
        const schema::Table* tbl, const schema::Index& idx, const DynamicArray<ColumnValue>& values, U64 pk_length,
        U64 ck_length
    ) {
        if (idx.col_idx >= values.length || !indexable(values[idx.col_idx])) {
            return 0;
        }
        const ColumnValue& cv       = values[idx.col_idx];
        const type::Type&  col_type = tbl->cols[idx.col_idx].type;
        U64                prefix   = 0;
        if (schema::indexes_whole_value(col_type, idx.kind)) {
            prefix = key::encode_index_prefix(cv, col_type).length;
        } else {
            for (const auto& e : enumerate_collection_entries(cv)) {
                prefix = max(prefix, encode_collection_index_prefix(e, idx.kind, col_type).length);
            }
        }
        return prefix + pk_length + ck_length;
    }

    IndexKeyLength longest_index_key(const schema::Table* tbl, const DynamicArray<ColumnValue>& values, U64 pk_length, U64 ck_length) {
        IndexKeyLength longest{};
        for (const auto& idx : tbl->indexes) {
            U64 length = index_key_length(tbl, idx, values, pk_length, ck_length);
            if (length > longest.length) {
                longest = IndexKeyLength{.length = length, .index = &idx};
            }
        }
        return longest;
    }

    static bool contains_entry(const DynamicArray<CollectionIndexEntry>& entries, const CollectionIndexEntry& entry, schema::IndexKind kind) {
        for (const CollectionIndexEntry& e : entries) {
            if (collection_entry_equal(e, entry, kind)) {
                return true;
            }
        }
        return false;
    }

    static bool is_indexed(const schema::Index& idx, const DynamicArray<ColumnValue>& values) {
        return idx.col_idx < values.length && indexable(values[idx.col_idx]);
    }

    // `old_values` and `new_values` as in update_indexes
    static coroutine::Task<void> update_index(
        pager::WriteHandle tx, const schema::Table* tbl, const schema::Index& idx, KeyView pk, KeyView ck,
        const DynamicArray<ColumnValue>& old_values, const DynamicArray<ColumnValue>& new_values
    ) {
        const type::Type& col_type = tbl->cols[idx.col_idx].type;
        auto              tree     = schema::index_btree(idx, tx);
        auto              add      = [&](const DynamicArray<U8>& prefix) -> coroutine::Task<void> {
            DynamicArray<U8> key = key::make_full_index_key(prefix, pk, ck);
            co_await put_record(tree, KeyView(key.ptr, U16(key.length)), {});
        };
        auto drop = [&](const DynamicArray<U8>& prefix) -> coroutine::Task<void> {
            DynamicArray<U8> key = key::make_full_index_key(prefix, pk, ck);
            co_await remove_record(tree, KeyView(key.ptr, U16(key.length)));
        };

        bool had = is_indexed(idx, old_values);
        bool has = is_indexed(idx, new_values);
        if (schema::indexes_whole_value(col_type, idx.kind)) {
            DynamicArray<U8> old_prefix = had ? key::encode_index_prefix(old_values[idx.col_idx], col_type) : DynamicArray<U8>{};
            DynamicArray<U8> new_prefix = has ? key::encode_index_prefix(new_values[idx.col_idx], col_type) : DynamicArray<U8>{};
            // @profile an update that leaves the value as it was leaves the index as it was
            if (had && has && old_prefix == new_prefix) {
                co_return;
            }
            if (had) {
                co_await drop(old_prefix);
            }
            if (has) {
                co_await add(new_prefix);
            }
            co_return;
        }
        using Entries       = DynamicArray<CollectionIndexEntry>;
        Entries old_entries = had ? enumerate_collection_entries(old_values[idx.col_idx]) : Entries{};
        Entries new_entries = has ? enumerate_collection_entries(new_values[idx.col_idx]) : Entries{};
        for (const CollectionIndexEntry& e : old_entries) {
            if (!contains_entry(new_entries, e, idx.kind)) {
                co_await drop(encode_collection_index_prefix(e, idx.kind, col_type));
            }
        }
        for (const CollectionIndexEntry& e : new_entries) {
            if (!contains_entry(old_entries, e, idx.kind)) {
                co_await add(encode_collection_index_prefix(e, idx.kind, col_type));
            }
        }
    }

    coroutine::Task<void> update_indexes(
        pager::WriteHandle tx, schema::Table* tbl, TArrayView<const U8, U16> pk_view, TArrayView<const U8, U16> ck_bytes,
        const DynamicArray<ColumnValue>& old_values, const DynamicArray<ColumnValue>& new_values
    ) {
        for (const schema::Index& idx : tbl->indexes) {
            co_await update_index(tx, tbl, idx, pk_view, ck_bytes, old_values, new_values);
        }
    }

    static coroutine::Task<Optional<AutoString8>> backfill_row(
        pager::WriteHandle tx, const schema::Table* tbl, const schema::Index& idx, KeyView pk, const RowSource& source, S64 now_ms
    ) {
        cells::Row row;
        co_await read_row(tx, tbl, source, now_ms, row);
        U64 ck_length = source.clustering_key.length;
        U64 length    = index_key_length(tbl, idx, row.values, pk.length, ck_length);
        if (length > MAX_STORED_KEY_BYTES) {
            co_return fmt(
                "Cannot index value of size %llu for index %s (maximum allowed size=%llu)",
                (unsigned long long)(length - pk.length - ck_length), idx.name.c_str,
                (unsigned long long)(max(MAX_STORED_KEY_BYTES, pk.length + ck_length) - pk.length - ck_length)
            );
        }
        co_await update_index(tx, tbl, idx, pk, source.clustering_key, {}, row.values);
        co_return Optional<AutoString8>{};
    }

    coroutine::Task<Optional<AutoString8>> backfill_index(
        pager::WriteHandle tx, schema::Table* tbl, schema::Index& idx
    ) {
        S64  now_ms     = S64(os::unix_ms_now());
        bool clustered  = schema::has_clustering_keys(*tbl);
        auto partitions = schema::partition_btree(*tbl, tx);
        for (auto it = co_await btree::begin<KeyView>(partitions); it != btree::end<KeyView>(partitions); co_await it.advance()) {
            DynamicArray<U8> key    = partition_tree::key_of(it);
            StoredRecord     record = partition_tree::stored_record(*it);
            KeyView          pk{key.ptr, U16(key.length)};
            RowSource        source{.partition_columns = partition_tree::stored_columns(*it)};
            (clustered ? source.partition : source.row) = record;
            // @note a static column is indexed once per partition, under an empty clustering key
            if (!clustered || tbl->cols[idx.col_idx].is_static) {
                if (Optional<AutoString8> error = co_await backfill_row(tx, tbl, idx, pk, source, now_ms)) {
                    co_return error;
                }
                continue;
            }
            auto rows = schema::clustering_btree(*tbl, tx, co_await clustering_page(tx, record));
            for (auto row_it = co_await btree::begin<StoredRecord>(rows); row_it != btree::end<StoredRecord>(rows); co_await row_it.advance()) {
                source.clustering_key = row_it.key();
                source.row            = *row_it;
                if (Optional<AutoString8> error = co_await backfill_row(tx, tbl, idx, pk, source, now_ms)) {
                    co_return error;
                }
            }
        }
        co_return Optional<AutoString8>{};
    }
}
