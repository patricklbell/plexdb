module;
#include <coroutine>
#include <cstring>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.storage.rows;

import plexdb.bytes;
import plexdb.btree;
import plexdb.btree.types;
import plexdb.os;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;
import plexdb.dynamic.containers;

import cql.engine.storage.key;
import cql.engine.storage.partition_tree;
import cql.language.types;

using namespace cql::column_types;

namespace cql::engine {
    static void clear_slots(cells::Row& row, U64 column_count) {
        resize(row.values, column_count);
        resize(row.cells, column_count);
        clear(row.elements);
        resize(row.elements, column_count);
        for (U64 slot = 0; slot < column_count; slot++) {
            row.values[slot] = ColumnValue{Null{}};
            row.cells[slot]  = {};
        }
        row.marker   = {};
        row.deletion = {};
    }

    static io::RowHeader take_row(
        ByteReader stored, const schema::Table* tbl, S64 now_ms, bool with_elements, WantedSlots wanted, cells::Row& row
    ) {
        RowParts parts = split_row(stored, tbl);
        take_cells(parts, tbl, now_ms, with_elements, wanted, row);
        return parts.header;
    }

    static ByteReader reader_of(KeyView key) {
        return plexdb::reader_of({key.ptr, key.length});
    }

    coroutine::Task<io::RowHeader> read_row(
        pager::ReadHandle tx, const schema::Table* tbl, const RowSource& source, S64 now_ms, cells::Row& row, bool with_elements, WantedSlots wanted
    ) {
        clear_slots(row, tbl->cols.length);
        take_key_columns(reader_of(source.partition_columns), tbl, tbl->partition_key_col_indices, wanted, row);
        take_key_columns(reader_of(source.clustering_key), tbl, tbl->clustering_key_col_indices, wanted, row);

        DynamicArray<U8> buffer;
        if (source.partition.length > 0) {
            ByteReader partition = plexdb::reader_of(co_await load_record(tx, source.partition, buffer));
            take<U64>(partition); // the clustering tree's page
            if (remaining(partition) > 0) {
                take_row(partition, tbl, now_ms, with_elements, wanted, row);
            }
        }
        if (source.row.length == 0) {
            co_return io::RowHeader{};
        }
        co_return take_row(plexdb::reader_of(co_await load_record(tx, source.row, buffer)), tbl, now_ms, with_elements, wanted, row);
    }

    coroutine::Task<io::RowHeader> read_row_header(pager::ReadHandle tx, const RowSource& source) {
        if (source.row.length == 0) {
            co_return io::RowHeader{};
        }
        ByteReader stored = plexdb::reader_of(co_await load_record_head(tx, source.row));
        co_return take_row_header(stored);
    }

    coroutine::Task<RowSource> find_row(pager::ReadHandle tx, const schema::Table& tbl, KeyView partition_key, KeyView clustering_key, UniquePtr<U8>& overflow) {
        auto         partitions = schema::partition_btree(tbl, tx);
        StoredRecord partition  = co_await partition_tree::find(partitions, tbl, partition_key, overflow);
        if (partition.length == 0) {
            co_return RowSource{};
        }
        KeyView columns = partition_tree::columns_of(partition_key);
        if (!schema::has_clustering_keys(tbl)) {
            co_return RowSource{.partition_columns = columns, .row = partition};
        }
        RowSource source{.partition_columns = columns, .clustering_key = clustering_key, .partition = partition};
        if (clustering_key.length > 0) {
            auto rows  = schema::clustering_btree(tbl, tx, co_await clustering_page(tx, partition));
            source.row = co_await find_record(rows, clustering_key);
        }
        co_return source;
    }

    bool is_regular_slot(const schema::Table* tbl, U64 slot) {
        const schema::Column& c = tbl->cols[slot];
        return !c.is_static && c.key_kind == schema::KeyKind::None;
    }

    bool is_static_slot(const schema::Table* tbl, U64 slot) {
        return tbl->cols[slot].is_static;
    }

    DynamicArray<U64> liveness_slots(const schema::Table* tbl) {
        DynamicArray<U64> slots;
        for (U64 i = 0; i < tbl->cols.length; i++) {
            if (is_regular_slot(tbl, i) && !tbl->cols[i].dropped) {
                push_back(slots, i);
            }
        }
        return slots;
    }

    DynamicArray<U8> encode_row(const schema::Table* tbl, const cells::Row& row, const io::RowHeader& header) {
        DynamicArray<U8> out;
        put_row(out, tbl, row, header, is_regular_slot);
        return out;
    }

    DynamicArray<U8> encode_partition(const schema::Table* tbl, U64 clustering_page, const cells::Row& row) {
        bool any_static = false;
        // @note a dropped column keeps the cells written after its drop
        for (U64 slot = 0; slot < tbl->cols.length; slot++) {
            any_static = any_static || (is_static_slot(tbl, slot) && cells::is_written(row.cells[slot]));
        }
        DynamicArray<U8> out;
        put(out, clustering_page);
        if (any_static) {
            put_row(out, tbl, row, io::RowHeader{}, is_static_slot);
        }
        return out;
    }

    coroutine::Task<RowRange> create_table_range_it(
        pager::ReadHandle tx, schema::Table* tbl, const KeyBounds& partitions, TArrayView<const KeyBounds, U64> ranges, bool reverse_clustering
    ) {
        using btree::SearchStrategy;
        RowIterator start        = create_table_end_it(tx, tbl);
        RowIterator stop         = create_table_end_it(tx, tbl);
        start.ranges             = ranges;
        start.reverse_clustering = reverse_clustering;
        start.single_partition   = partitions.is_equality;
        if (partitions.is_equality) {
            start.partition_it = co_await partition_tree::seek<SearchStrategy::RequireEquality>(start.partition_btree, *tbl, partitions.begin);
        } else if (!partitions.has_begin) {
            start.partition_it = co_await btree::begin<KeyView>(start.partition_btree);
        } else if (partitions.begin_inclusive) {
            start.partition_it = co_await partition_tree::seek<SearchStrategy::FirstGreaterEqual>(start.partition_btree, *tbl, partitions.begin);
        } else {
            start.partition_it = co_await partition_tree::seek<SearchStrategy::FirstGreater>(start.partition_btree, *tbl, partitions.begin);
        }
        assert_true(partitions.is_equality || !partitions.has_end, "partitions are read by name or to the last");
        co_await find_first_row(start, stop);
        co_return RowRange{move(start), move(stop)};
    }
}
