module;
#include <coroutine>

module cql.engine.storage.row_store;

import plexdb.blob;
import plexdb.btree;
import plexdb.btree.types;
import plexdb.os;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.language.types;
import cql.engine.execute.evaluator;
import cql.engine.storage.io;
import cql.engine.storage.key;
import cql.engine.storage.partition_tree;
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

    // @note rows the engine writes itself carry timestamp 0 and never expire
    static cells::Row cells_of(const schema::Table& tbl, const Row& row) {
        cells::Row out = cells::empty_row(tbl.cols.length);
        out.marker     = cells::RowMarker{.ts_us = 0, .expiry_ms = 0};
        out.values     = row;
        for (U64 i = 0; i < row.length; i++) {
            if (type_matches_tag<Null>(row[i]) || !is_regular_slot(&tbl, i)) {
                continue;
            }
            if (type::is_multi_cell(tbl.cols[i].type)) {
                cells::set_elements(out, i, cells::elements_of(row[i], tbl.cols[i].type, cells::live_cell(0)), tbl.cols[i].type, 0);
            } else {
                out.cells[i] = cells::live_cell(0);
            }
        }
        return out;
    }

    static schema::ClusteringBTree<pager::ReadHandle> clustering_btree(const schema::Table& tbl, pager::ReadHandle tx, U64 page) {
        return {tx, page, schema::make_clustering_key_policy(tbl), btree::FixedValuePolicy<sizeof(U64)>{}};
    }

    static schema::ClusteringBTree<pager::WriteHandle> clustering_btree(const schema::Table& tbl, pager::WriteHandle tx, U64 page) {
        return {tx, page, schema::make_clustering_key_policy(tbl), btree::FixedValuePolicy<sizeof(U64)>{}};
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
        cells::Row                       stored     = cells_of(tbl, row);
        io::RowHeader                    header     = io::make_row_header(stored, cells::Liveness{.live = true, .expiry_ms = 0});
        DynamicArray<U8>                 pk_bytes   = key::encode_partition_key(tbl, {row.ptr, row.length});
        auto                             partitions = schema::partition_btree(tbl, tx);
        Optional<schema::PartitionEntry> entry      = co_await partition_tree::find<schema::PartitionEntry>(partitions, tbl, view(pk_bytes));

        if (!schema::has_clustering_keys(tbl)) {
            U64 page = co_await write_row_blob(tx, &tbl, stored, header, entry ? entry->data_page : 0);
            if (!entry) {
                co_await partition_tree::put(partitions, tbl, view(pk_bytes), schema::PartitionEntry{page, 0});
            }
            co_return;
        }

        if (!entry) {
            schema::PartitionEntry created{};
            created.data_page     = co_await btree::create_paged(tx, schema::make_clustering_key_policy(tbl), btree::FixedValuePolicy<sizeof(U64)>{});
            cells::Row static_row = cells::empty_row(tbl.cols.length);
            static_row.values     = row;
            co_await rewrite_static(tx, created, &tbl, move(static_row));
            co_await partition_tree::put(partitions, tbl, view(pk_bytes), created);
            entry = created;
        }
        auto             rows     = clustering_btree(tbl, tx, entry->data_page);
        DynamicArray<U8> ck_bytes = encode_clustering_of(tbl, row, tbl.clustering_key_col_indices.length);
        Optional<U64>    existing = co_await btree::tfind<U64>(rows, view(ck_bytes));
        U64              page     = co_await write_row_blob(tx, &tbl, stored, header, existing ? *existing : 0);
        if (!existing) {
            co_await btree::tinsert(rows, view(ck_bytes), page);
        }
    }

    coroutine::Task<void> delete_rows(pager::WriteHandle tx, const schema::Table& tbl, const Row& key, U16 clustering_prefix) {
        DynamicArray<U8>                 pk_bytes   = key::encode_partition_key(tbl, {key.ptr, key.length});
        auto                             partitions = schema::partition_btree(tbl, tx);
        Optional<schema::PartitionEntry> entry      = co_await partition_tree::find<schema::PartitionEntry>(partitions, tbl, view(pk_bytes));
        if (!entry) {
            co_return;
        }
        if (!schema::has_clustering_keys(tbl)) {
            co_await remove_blob(tx, entry->data_page);
            co_await partition_tree::remove<schema::PartitionEntry>(partitions, tbl, view(pk_bytes));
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
        auto first = co_await btree::begin<U64>(rows);
        if (first == btree::end<U64>(rows)) {
            co_await remove_blob(tx, entry->static_page);
            co_await partition_tree::remove<schema::PartitionEntry>(partitions, tbl, view(pk_bytes));
        }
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
        Optional<schema::PartitionEntry> entry      = co_await partition_tree::find<schema::PartitionEntry>(partitions, tbl, view(pk_bytes));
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
                push_back(entries, partition_tree::entry_of(it));
                co_await it.advance();
            }
        }
        for (const schema::PartitionEntry& entry : entries) {
            co_await read_partition_rows(tx, tbl, entry, nullptr, out);
        }
        co_return out;
    }
}
