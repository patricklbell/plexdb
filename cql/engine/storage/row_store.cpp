module;
#include <coroutine>

module cql.engine.storage.row_store;

import plexdb.blob;
import plexdb.btree;
import plexdb.btree.types;
import plexdb.os;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.engine.execute.evaluator;
import cql.engine.storage.io;
import cql.engine.storage.key;
import cql.engine.storage.rows;

namespace cql::engine::row_store {
    using KeyView = TArrayView<const U8, U16>;

    static KeyView view(const DynamicArray<U8>& bytes) {
        return KeyView(bytes.ptr, static_cast<U16>(bytes.length));
    }

    static DynamicArray<U8> copy_key(KeyView key) {
        DynamicArray<U8> out;
        resize(out, U64(key.length));
        os::memory_copy(out.ptr, key.ptr, key.length);
        return out;
    }

    static DynamicArray<U8> encode_clustering_of(const schema::Table& tbl, const Row& row, U64 count) {
        DynamicArray<Evaluated> evals;
        reserve(evals, count);
        for (U64 i = 0; i < count; i++) {
            push_back(evals, Evaluated{row[tbl.clustering_key_col_indices[i]]});
        }
        return key::encode_clustering_prefix(tbl, {evals.ptr, evals.length});
    }

    static DynamicArray<bool> presence(const Row& row) {
        DynamicArray<bool> present;
        resize(present, row.length);
        for (U64 i = 0; i < row.length; i++) {
            present[i] = !type_matches_tag<Null>(row[i]);
        }
        return present;
    }

    static schema::ClusteringBTree<pager::ReadHandle> clustering_btree(const schema::Table& tbl, pager::ReadHandle tx, U64 page) {
        return {tx, page, schema::make_clustering_key_policy(tbl), btree::FixedValuePolicy<sizeof(U64)>{}};
    }

    static schema::ClusteringBTree<pager::WriteHandle> clustering_btree(const schema::Table& tbl, pager::WriteHandle tx, U64 page) {
        return {tx, page, schema::make_clustering_key_policy(tbl), btree::FixedValuePolicy<sizeof(U64)>{}};
    }

    static coroutine::Task<void> remove_blob(pager::WriteHandle tx, U64 page) {
        blob::BlobDynamicPaged<pager::WriteHandle> b;
        co_await blob::load(b, tx, page);
        co_await blob::remove(b);
    }

    Row empty_row(const schema::Table& tbl) {
        Row row;
        resize(row, tbl.cols.length);
        for (ColumnValue& v : row) {
            v = ColumnValue{Null{}};
        }
        return row;
    }

    coroutine::Task<void> put_row(pager::WriteHandle tx, const schema::Table& tbl, const Row& row) {
        assert_true(tbl.indexes.length == 0, "row_store does not maintain secondary indexes");
        DynamicArray<bool>                       present = presence(row);
        DynamicArray<Optional<io::CellMetadata>> no_cell_meta;
        DynamicArray<U8>                         pk_bytes   = key::encode_partition_key(tbl, {row.ptr, row.length});
        auto                                     partitions = schema::partition_btree(tbl, tx);
        Optional<schema::PartitionEntry>         entry      = co_await btree::tfind<schema::PartitionEntry>(partitions, view(pk_bytes));

        if (!schema::has_clustering_keys(tbl)) {
            U64 page = co_await write_row_blob(tx, &tbl, row, present, no_cell_meta, {}, entry ? entry->data_page : 0);
            if (!entry) {
                co_await btree::tinsert(partitions, view(pk_bytes), schema::PartitionEntry{page, 0});
            }
            co_return;
        }

        if (!entry) {
            schema::PartitionEntry created{};
            created.data_page = co_await btree::create_paged(tx, schema::make_clustering_key_policy(tbl), btree::FixedValuePolicy<sizeof(U64)>{});
            co_await rewrite_static(tx, created, &tbl, row, present);
            co_await btree::tinsert(partitions, view(pk_bytes), created);
            entry = created;
        }
        auto             rows     = clustering_btree(tbl, tx, entry->data_page);
        DynamicArray<U8> ck_bytes = encode_clustering_of(tbl, row, tbl.clustering_key_col_indices.length);
        Optional<U64>    existing = co_await btree::tfind<U64>(rows, view(ck_bytes));
        U64              page     = co_await write_row_blob(tx, &tbl, row, present, no_cell_meta, {}, existing ? *existing : 0);
        if (!existing) {
            co_await btree::tinsert(rows, view(ck_bytes), page);
        }
    }

    coroutine::Task<void> delete_rows(pager::WriteHandle tx, const schema::Table& tbl, const Row& key, U16 clustering_prefix) {
        DynamicArray<U8>                 pk_bytes   = key::encode_partition_key(tbl, {key.ptr, key.length});
        auto                             partitions = schema::partition_btree(tbl, tx);
        Optional<schema::PartitionEntry> entry      = co_await btree::tfind<schema::PartitionEntry>(partitions, view(pk_bytes));
        if (!entry) {
            co_return;
        }
        if (!schema::has_clustering_keys(tbl)) {
            co_await remove_blob(tx, entry->data_page);
            co_await btree::remove(partitions, view(pk_bytes));
            co_return;
        }

        auto             rows   = clustering_btree(tbl, tx, entry->data_page);
        DynamicArray<U8> prefix = encode_clustering_of(tbl, key, clustering_prefix);
        struct Doomed {
            DynamicArray<U8> key;
            U64              page;
        };
        DynamicArray<Doomed> doomed;
        {
            auto it  = co_await btree::find_it<U64, btree::SearchStrategy::FirstGreaterEqual>(rows, view(prefix));
            auto end = btree::end<U64>(rows);
            // @note a prefix compares equal to every key it starts
            while (it != end && key::compare_clustering(tbl, it.key(), view(prefix)) == Ordering::Equal) {
                push_back(doomed, Doomed{copy_key(it.key()), *it});
                co_await it.advance();
            }
        }
        for (const Doomed& d : doomed) {
            co_await remove_blob(tx, d.page);
            co_await btree::remove(rows, view(d.key));
        }
        co_await remove_partition_if_empty(tx, &tbl, view(pk_bytes), *entry);
    }

    static coroutine::Task<void> read_partition_rows(pager::ReadHandle tx, const schema::Table& tbl, const schema::PartitionEntry& entry, const DynamicArray<U8>* prefix, DynamicArray<Row>& out) {
        if (!schema::has_clustering_keys(tbl)) {
            Row                row;
            DynamicArray<bool> present;
            co_await read_row_into(tx, &tbl, entry.data_page, 0, row, present);
            push_back(out, move(row));
            co_return;
        }
        auto rows = clustering_btree(tbl, tx, entry.data_page);
        auto it   = prefix != nullptr ? co_await btree::find_it<U64, btree::SearchStrategy::FirstGreaterEqual>(rows, view(*prefix)) : co_await btree::begin<U64>(rows);
        auto end  = btree::end<U64>(rows);
        while (it != end && (prefix == nullptr || key::compare_clustering(tbl, it.key(), view(*prefix)) == Ordering::Equal)) {
            Row                row;
            DynamicArray<bool> present;
            co_await read_row_into(tx, &tbl, *it, entry.static_page, row, present, nullptr, nullptr, it.key());
            push_back(out, move(row));
            co_await it.advance();
        }
    }

    coroutine::Task<DynamicArray<Row>> read_rows(pager::ReadHandle tx, const schema::Table& tbl, const Row& key, U16 clustering_prefix) {
        DynamicArray<Row>                out;
        DynamicArray<U8>                 pk_bytes   = key::encode_partition_key(tbl, {key.ptr, key.length});
        auto                             partitions = schema::partition_btree(tbl, tx);
        Optional<schema::PartitionEntry> entry      = co_await btree::tfind<schema::PartitionEntry>(partitions, view(pk_bytes));
        if (!entry) {
            co_return out;
        }
        DynamicArray<U8> prefix = clustering_prefix > 0 ? encode_clustering_of(tbl, key, clustering_prefix) : DynamicArray<U8>{};
        co_await read_partition_rows(tx, tbl, *entry, clustering_prefix > 0 ? &prefix : nullptr, out);
        co_return out;
    }

    coroutine::Task<DynamicArray<Row>> read_all(pager::ReadHandle tx, const schema::Table& tbl) {
        DynamicArray<Row>                    out;
        DynamicArray<schema::PartitionEntry> entries;
        {
            auto partitions = schema::partition_btree(tbl, tx);
            auto it         = co_await btree::begin<schema::PartitionEntry>(partitions);
            auto end        = btree::end<schema::PartitionEntry>(partitions);
            while (it != end) {
                push_back(entries, *it);
                co_await it.advance();
            }
        }
        for (const schema::PartitionEntry& entry : entries) {
            co_await read_partition_rows(tx, tbl, entry, nullptr, out);
        }
        co_return out;
    }
}
