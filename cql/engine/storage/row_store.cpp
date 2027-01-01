module;
#include <coroutine>

module cql.engine.storage.row_store;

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
        DynamicArray<ColumnValue> values;
        reserve(values, count);
        for (U64 i = 0; i < count; i++) {
            push_back(values, row[tbl.clustering_key_col_indices[i]]);
        }
        return key::encode_clustering_prefix(tbl, {values.ptr, values.length});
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
        cells::Row       stored     = cells_of(tbl, row);
        DynamicArray<U8> record     = encode_row(&tbl, stored, io::make_row_header(stored, cells::Liveness{.live = true, .expiry_ms = 0}));
        DynamicArray<U8> pk_bytes   = key::encode_partition_key(tbl, {row.ptr, row.length});
        auto             partitions = schema::partition_btree(tbl, tx);
        if (!schema::has_clustering_keys(tbl)) {
            co_await partition_tree::put(partitions, tbl, view(pk_bytes), record);
            co_return;
        }
        UniquePtr<U8> overflow;
        StoredRecord  partition = co_await partition_tree::find(partitions, tbl, view(pk_bytes), overflow);
        U64           page      = partition.length > 0 ? co_await clustering_page(tx, partition) : co_await schema::create_record_btree(tx);
        if (partition.length == 0) {
            co_await partition_tree::put(partitions, tbl, view(pk_bytes), encode_partition(&tbl, page, cells::empty_row(tbl.cols.length)));
        }
        auto             rows     = schema::clustering_btree(tbl, tx, page);
        DynamicArray<U8> ck_bytes = encode_clustering_of(tbl, row, tbl.clustering_key_col_indices.length);
        co_await put_record(rows, view(ck_bytes), record);
    }

    coroutine::Task<void> delete_rows(pager::WriteHandle tx, const schema::Table& tbl, const Row& key, U16 clustering_prefix) {
        DynamicArray<U8> pk_bytes   = key::encode_partition_key(tbl, {key.ptr, key.length});
        auto             partitions = schema::partition_btree(tbl, tx);
        UniquePtr<U8>    overflow;
        StoredRecord     partition = co_await partition_tree::find(partitions, tbl, view(pk_bytes), overflow);
        if (partition.length == 0) {
            co_return;
        }
        if (!schema::has_clustering_keys(tbl)) {
            co_await partition_tree::remove(partitions, tbl, view(pk_bytes));
            co_return;
        }

        auto                           rows   = schema::clustering_btree(tbl, tx, co_await clustering_page(tx, partition));
        DynamicArray<U8>               prefix = encode_clustering_of(tbl, key, clustering_prefix);
        DynamicArray<DynamicArray<U8>> doomed;
        {
            auto it  = co_await btree::find_it<StoredRecord, btree::SearchStrategy::FirstGreaterEqual>(rows, view(prefix));
            auto end = btree::end<StoredRecord>(rows);
            // @note a prefix compares equal to every key it starts
            while (it != end && key::compare_clustering(tbl, it.key(), view(prefix)) == Ordering::Equal) {
                push_back(doomed, copy_key(it.key()));
                co_await it.advance();
            }
        }
        for (const DynamicArray<U8>& ck : doomed) {
            co_await remove_record(rows, view(ck));
        }
        if (co_await btree::size(rows) == 0) {
            co_await partition_tree::remove(partitions, tbl, view(pk_bytes));
        }
    }

    static coroutine::Task<void> read_partition_rows(pager::ReadHandle tx, const schema::Table& tbl, KeyView partition_columns, StoredRecord partition, const DynamicArray<U8>* prefix, DynamicArray<Row>& out) {
        S64 now_ms = S64(os::unix_ms_now());
        if (!schema::has_clustering_keys(tbl)) {
            cells::Row row;
            co_await read_row(tx, &tbl, {.partition_columns = partition_columns, .row = partition}, now_ms, row);
            push_back(out, move(row.values));
            co_return;
        }
        auto rows = schema::clustering_btree(tbl, tx, co_await clustering_page(tx, partition));
        auto it   = prefix != nullptr ? co_await btree::find_it<StoredRecord, btree::SearchStrategy::FirstGreaterEqual>(rows, view(*prefix)) : co_await btree::begin<StoredRecord>(rows);
        auto end  = btree::end<StoredRecord>(rows);
        while (it != end && (prefix == nullptr || key::compare_clustering(tbl, it.key(), view(*prefix)) == Ordering::Equal)) {
            cells::Row row;
            co_await read_row(tx, &tbl, {.partition_columns = partition_columns, .clustering_key = it.key(), .row = *it, .partition = partition}, now_ms, row);
            push_back(out, move(row.values));
            co_await it.advance();
        }
    }

    coroutine::Task<DynamicArray<Row>> read_rows(pager::ReadHandle tx, const schema::Table& tbl, const Row& key, U16 clustering_prefix) {
        DynamicArray<Row> out;
        DynamicArray<U8>  pk_bytes   = key::encode_partition_key(tbl, {key.ptr, key.length});
        auto              partitions = schema::partition_btree(tbl, tx);
        UniquePtr<U8>     overflow;
        StoredRecord      partition = co_await partition_tree::find(partitions, tbl, view(pk_bytes), overflow);
        if (partition.length == 0) {
            co_return out;
        }
        DynamicArray<U8> prefix = clustering_prefix > 0 ? encode_clustering_of(tbl, key, clustering_prefix) : DynamicArray<U8>{};
        co_await read_partition_rows(tx, tbl, partition_tree::columns_of(view(pk_bytes)), partition, clustering_prefix > 0 ? &prefix : nullptr, out);
        co_return out;
    }

    coroutine::Task<DynamicArray<Row>> read_all(pager::ReadHandle tx, const schema::Table& tbl) {
        DynamicArray<Row> out;
        auto              partitions = schema::partition_btree(tbl, tx);
        for (auto it = co_await btree::begin<KeyView>(partitions); it != btree::end<KeyView>(partitions); co_await it.advance()) {
            co_await read_partition_rows(tx, tbl, partition_tree::stored_columns(*it), partition_tree::stored_record(*it), nullptr, out);
        }
        co_return out;
    }
}
