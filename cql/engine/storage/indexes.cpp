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
            } else if constexpr (SameAs<T, DynamicSet<NestedColumnValue>>) {
                for (auto it = v.begin(); it != v.end(); ++it) {
                    push_back(out, CollectionIndexEntry{*it, NestedColumnValue{}, false});
                }
            } else if constexpr (SameAs<T, DynamicMap<NestedColumnValue, NestedColumnValue>>) {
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
                    return key::encode_index_prefix_from_cv(e.key.value, get<type::List>(col_type.value).element);
                }
                if (type_matches_tag<type::Vector>(col_type.value)) {
                    return key::encode_index_prefix_from_cv(e.key.value, get<type::Vector>(col_type.value).element);
                }
                if (type_matches_tag<type::Set>(col_type.value)) {
                    return key::encode_index_prefix_from_cv(e.key.value, get<type::Set>(col_type.value).key);
                }
                // Map<K,V>: index the value half.
                return key::encode_index_prefix_from_cv(e.map_value.value, get<type::Map>(col_type.value).value);
            }
            case schema::IndexKind::Keys: {
                return key::encode_index_prefix_from_cv(e.key.value, get<type::Map>(col_type.value).key);
            }
            case schema::IndexKind::Entries: {
                const auto&      m       = get<type::Map>(col_type.value);
                DynamicArray<U8> out     = key::encode_index_prefix_from_cv(e.key.value, m.key);
                DynamicArray<U8> val_buf = key::encode_index_prefix_from_cv(e.map_value.value, m.value);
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

    static U64 index_key_length(const schema::Table* tbl, const schema::Index& idx, const DynamicArray<ColumnValue>& values, U64 pk_length, U64 ck_length) {
        if (idx.col_idx >= values.length || !indexable(values[idx.col_idx])) {
            return 0;
        }
        const ColumnValue& cv       = values[idx.col_idx];
        const type::Type&  col_type = tbl->cols[idx.col_idx].type;
        U64                prefix   = 0;
        if (schema::indexes_whole_value(col_type, idx.kind)) {
            prefix = key::encode_index_prefix_from_cv(cv, col_type).length;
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

    static coroutine::Task<void> apply_index_entry_diff(
        pager::WriteHandle                     tx,
        schema::Index&                         idx,
        const type::Type&                      col_type,
        TArrayView<const CollectionIndexEntry> removed,
        TArrayView<const CollectionIndexEntry> added,
        TArrayView<const U8, U16>              pk_bytes,
        TArrayView<const U8, U16>              ck_bytes,
        schema::IndexEntry                     entry_value
    ) {
        auto idx_tree = schema::index_btree(idx, tx);
        for (const auto& e : removed) {
            DynamicArray<U8> prefix = encode_collection_index_prefix(e, idx.kind, col_type);
            DynamicArray<U8> ikey   = key::make_full_index_key(prefix, pk_bytes, ck_bytes);
            auto             kv     = TArrayView<const U8, U16>(ikey.ptr, static_cast<U16>(ikey.length));
            co_await btree::remove(idx_tree, kv);
        }
        for (const auto& e : added) {
            DynamicArray<U8> prefix = encode_collection_index_prefix(e, idx.kind, col_type);
            DynamicArray<U8> ikey   = key::make_full_index_key(prefix, pk_bytes, ck_bytes);
            auto             kv     = TArrayView<const U8, U16>(ikey.ptr, static_cast<U16>(ikey.length));
            co_await btree::tinsert(idx_tree, kv, entry_value);
        }
    }

    coroutine::Task<void> update_indexes(pager::WriteHandle tx, schema::Table* tbl, TArrayView<const U8, U16> pk_view, TArrayView<const U8, U16> ck_bytes, schema::IndexEntry entry_value, const DynamicArray<ColumnValue>& old_cv, const DynamicArray<bool>& old_present, const DynamicArray<ColumnValue>& new_cv, const DynamicArray<bool>& new_present) {
        if (tbl->indexes.length == 0) {
            co_return;
        }

        for (auto& idx : tbl->indexes) {
            U64               ci       = idx.col_idx;
            const type::Type& col_type = tbl->cols[ci].type;
            auto              idx_tree = schema::index_btree(idx, tx);

            if (schema::indexes_whole_value(col_type, idx.kind)) {
                bool old_has = ci < old_cv.length && old_present[ci] && indexable(old_cv[ci]);
                bool new_has = ci < new_cv.length && new_present[ci] && indexable(new_cv[ci]);
                if (old_has) {
                    DynamicArray<U8> old_key = key::make_full_index_key(
                        key::encode_index_prefix_from_cv(old_cv[ci], col_type), pk_view, ck_bytes
                    );
                    auto kv = TArrayView<const U8, U16>(old_key.ptr, static_cast<U16>(old_key.length));
                    co_await btree::remove(idx_tree, kv);
                }
                if (new_has) {
                    DynamicArray<U8> new_key = key::make_full_index_key(
                        key::encode_index_prefix_from_cv(new_cv[ci], col_type), pk_view, ck_bytes
                    );
                    auto kv = TArrayView<const U8, U16>(new_key.ptr, static_cast<U16>(new_key.length));
                    co_await btree::tinsert(idx_tree, kv, entry_value);
                }
                continue;
            }

            bool                               old_has = ci < old_cv.length && old_present[ci] && indexable(old_cv[ci]);
            bool                               new_has = ci < new_cv.length && new_present[ci] && indexable(new_cv[ci]);
            DynamicArray<CollectionIndexEntry> old_entries =
                old_has ? enumerate_collection_entries(old_cv[ci]) : DynamicArray<CollectionIndexEntry>{};
            DynamicArray<CollectionIndexEntry> new_entries =
                new_has ? enumerate_collection_entries(new_cv[ci]) : DynamicArray<CollectionIndexEntry>{};

            DynamicArray<CollectionIndexEntry> removed;
            DynamicArray<CollectionIndexEntry> added;
            for (const auto& oe : old_entries) {
                bool present_in_new = false;
                for (const auto& ne : new_entries) {
                    if (collection_entry_equal(oe, ne, idx.kind)) {
                        present_in_new = true;
                        break;
                    }
                }
                if (!present_in_new) {
                    push_back(removed, oe);
                }
            }
            for (const auto& ne : new_entries) {
                bool present_in_old = false;
                for (const auto& oe : old_entries) {
                    if (collection_entry_equal(ne, oe, idx.kind)) {
                        present_in_old = true;
                        break;
                    }
                }
                if (!present_in_old) {
                    push_back(added, ne);
                }
            }

            co_await apply_index_entry_diff(
                tx, idx, col_type,
                TArrayView<const CollectionIndexEntry>(removed.ptr, removed.length),
                TArrayView<const CollectionIndexEntry>(added.ptr, added.length),
                pk_view, ck_bytes, entry_value
            );
        }
    }

    static Optional<AutoString8> oversized_backfill_entry(const schema::Table* tbl, const schema::Index& idx, const DynamicArray<ColumnValue>& values, U64 pk_length, U64 ck_length, U64 max_key_bytes) {
        U64 length = index_key_length(tbl, idx, values, pk_length, ck_length);
        if (length <= max_key_bytes) {
            return {};
        }
        return fmt("Cannot index value of size %llu for index %s (maximum allowed size=%llu)", (unsigned long long)(length - pk_length - ck_length), idx.name.c_str, (unsigned long long)(max(max_key_bytes, pk_length + ck_length) - pk_length - ck_length));
    }

    coroutine::Task<Optional<AutoString8>> backfill_index(pager::WriteHandle tx, schema::Table* tbl, schema::Index& idx, U64 max_key_bytes) {
        const type::Type& col_type    = tbl->cols[idx.col_idx].type;
        bool              whole_value = schema::indexes_whole_value(col_type, idx.kind);
        U64               ci          = idx.col_idx;
        auto              idx_tree    = schema::index_btree(idx, tx);

        auto partitions = schema::partition_btree(*tbl, tx);
        auto part_it    = co_await btree::begin<schema::PartitionEntry>(partitions);
        auto part_end   = btree::end<schema::PartitionEntry>(partitions);

        while (part_it != part_end) {
            DynamicArray<U8> pk_bytes;
            {
                auto pk_key = part_it.key();
                resize(pk_bytes, U64(pk_key.length));
                os::memory_copy(pk_bytes.ptr, pk_key.ptr, pk_key.length);
            }
            auto pk_view = TArrayView<const U8, U16>(pk_bytes.ptr, static_cast<U16>(pk_bytes.length));

            schema::PartitionEntry entry = *part_it;

            // @note a static column is indexed once per partition, under an empty clustering key
            bool per_row = schema::has_clustering_keys(*tbl) && !tbl->cols[ci].is_static;
            if (per_row) {
                schema::ClusteringBTree ck_btree{
                    tx, entry.data_page,
                    schema::make_clustering_key_policy(*tbl), btree::FixedValuePolicy<sizeof(U64)>{}
                };
                auto ck_it  = co_await btree::begin<U64>(ck_btree);
                auto ck_end = btree::end<U64>(ck_btree);
                while (ck_it != ck_end) {
                    auto             ck_view = ck_it.key();
                    DynamicArray<U8> ck_buf;
                    resize(ck_buf, U64(ck_view.length));
                    os::memory_copy(ck_buf.ptr, ck_view.ptr, ck_view.length);
                    TArrayView<const U8, U16> ck_bytes{ck_buf.ptr, ck_view.length};

                    DynamicArray<ColumnValue> cv;
                    DynamicArray<bool>        present;
                    co_await read_row_into(tx, tbl, *ck_it, entry.static_page, cv, present, nullptr, nullptr, ck_bytes);

                    if (ci < cv.length && present[ci] && indexable(cv[ci])) {
                        if (Optional<AutoString8> error = oversized_backfill_entry(tbl, idx, cv, pk_view.length, ck_bytes.length, max_key_bytes)) {
                            co_return error;
                        }
                        schema::IndexEntry entry_value = {entry.static_page, *ck_it};
                        if (whole_value) {
                            DynamicArray<U8> ikey = key::make_full_index_key(
                                key::encode_index_prefix_from_cv(cv[ci], col_type), pk_view, ck_bytes
                            );
                            auto kv = TArrayView<const U8, U16>(ikey.ptr, static_cast<U16>(ikey.length));
                            co_await btree::tinsert(idx_tree, kv, entry_value);
                        } else {
                            auto entries = enumerate_collection_entries(cv[ci]);
                            co_await apply_index_entry_diff(
                                tx, idx, col_type,
                                TArrayView<const CollectionIndexEntry>{},
                                TArrayView<const CollectionIndexEntry>(entries.ptr, entries.length),
                                pk_view, ck_bytes, entry_value
                            );
                        }
                    }
                    co_await ck_it.advance();
                }
            } else {
                TArrayView<const U8, U16> ck_bytes{nullptr, 0};
                DynamicArray<ColumnValue> cv;
                DynamicArray<bool>        present;
                U64                       row_page = schema::has_clustering_keys(*tbl) ? 0 : entry.data_page;
                co_await read_row_into(tx, tbl, row_page, entry.static_page, cv, present);

                if (ci < cv.length && present[ci] && indexable(cv[ci])) {
                    if (Optional<AutoString8> error = oversized_backfill_entry(tbl, idx, cv, pk_view.length, 0, max_key_bytes)) {
                        co_return error;
                    }
                    schema::IndexEntry entry_value = {entry.static_page, row_page};
                    if (whole_value) {
                        DynamicArray<U8> ikey = key::make_full_index_key(
                            key::encode_index_prefix_from_cv(cv[ci], col_type), pk_view, ck_bytes
                        );
                        auto kv = TArrayView<const U8, U16>(ikey.ptr, static_cast<U16>(ikey.length));
                        co_await btree::tinsert(idx_tree, kv, entry_value);
                    } else {
                        auto entries = enumerate_collection_entries(cv[ci]);
                        co_await apply_index_entry_diff(
                            tx, idx, col_type,
                            TArrayView<const CollectionIndexEntry>{},
                            TArrayView<const CollectionIndexEntry>(entries.ptr, entries.length),
                            pk_view, ck_bytes, entry_value
                        );
                    }
                }
            }
            co_await part_it.advance();
        }
        co_return Optional<AutoString8>{};
    }

    coroutine::Task<void> read_old_row_for_reindex(
        pager::ReadHandle tx, schema::Table* tbl, U64 row_page, U64 static_page, TArrayView<const U8, U16> ck_bytes, bool have_indexes,
        DynamicArray<ColumnValue>& old_cv, DynamicArray<bool>& old_present
    ) {
        if (have_indexes) {
            co_await read_row_into(tx, tbl, row_page, static_page, old_cv, old_present, nullptr, nullptr, ck_bytes);
        }
    }

    coroutine::Task<void> clear_indexes_for_deleted_row(
        pager::WriteHandle tx, schema::Table* tbl, TArrayView<const U8, U16> pk_bytes, TArrayView<const U8, U16> ck_bytes, bool have_indexes,
        const DynamicArray<ColumnValue>& old_cv, const DynamicArray<bool>& old_present
    ) {
        if (have_indexes) {
            DynamicArray<ColumnValue> empty_cv;
            DynamicArray<bool>        empty_present;
            co_await update_indexes(tx, tbl, pk_bytes, ck_bytes, schema::IndexEntry{0, 0}, old_cv, old_present, empty_cv, empty_present);
        }
    }
}
