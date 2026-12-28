module;
#include <coroutine>
#include <cstring>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.storage.rows;

import plexdb.btree;
import plexdb.btree.types;
import plexdb.os;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;
import plexdb.dynamic.containers;

import cql.engine.storage.key;
import cql.language.codec;
import cql.language.types;

using namespace cql::column_types;

namespace cql::engine {
    static ColumnValue take_value(const U8*& p, const type::Type& type) {
        U64         size  = codec::stored_size(p, type);
        ColumnValue value = codec::decode_stored(p, size, type);
        p += size;
        return value;
    }

    static void take_elements(const U8*& p, const type::Type& type, S64 now_ms, cells::Row& row, U64 slot, bool with_elements) {
        if (with_elements) {
            cells::set_elements(row, slot, cells::decode_elements(p, type), type, now_ms);
        } else {
            cells::Assembled assembled = cells::assemble_stored_elements(p, type, now_ms);
            row.cells[slot]            = assembled.cell;
            row.values[slot]           = move(assembled.value);
        }
        p += cells::stored_elements_size(p);
    }

    static void take_cell(const U8*& p, const type::Type& type, S64 now_ms, cells::Row& row, U64 slot) {
        cells::CellHeader cell = io::take_cell_header(p);
        row.cells[slot]        = cell;
        const U8* value        = p;
        p += cells::has_stored_value(cell) ? codec::stored_size(p, type) : 0;
        if (cells::is_live(cell, now_ms)) {
            row.values[slot] = cells::has_stored_value(cell) ? take_value(value, type) : ColumnValue{Empty{}};
        }
    }

    io::RowHeader take_row_cells(const U8*& p, const schema::Table* tbl, S64 now_ms, cells::Row& row, bool with_elements) {
        io::RowHeader header = io::take_row_header(p);
        row.marker           = header.marker;
        row.deletion         = header.deletion;
        // @note a record stores only the columns the table had when it was written
        U64 column_count = os::memory_cast<U64>(p);
        assert_true(column_count <= tbl->cols.length, "a stored row has more columns than its table");
        const U8* mask = p + io::COLUMN_COUNT_BYTE_COUNT;
        p              = mask + ceil_div(column_count, io::MASK_BIT_COUNT) * io::MASK_BYTE_COUNT;
        for (U64 slot = 0; slot < column_count; slot++) {
            U64 word = os::memory_cast<U64>(mask + slot / io::MASK_BIT_COUNT * io::MASK_BYTE_COUNT);
            if ((word & (1_u64 << (slot % io::MASK_BIT_COUNT))) == 0) {
                continue;
            }
            const type::Type& type = tbl->cols[slot].type;
            if (type::is_multi_cell(type)) {
                take_elements(p, type, now_ms, row, slot, with_elements);
            } else {
                take_cell(p, type, now_ms, row, slot);
            }
        }
        return header;
    }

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

    coroutine::Task<io::RowHeader> read_row(
        pager::ReadHandle tx, const schema::Table* tbl, const RowSource& source, S64 now_ms, cells::Row& row, bool with_elements
    ) {
        clear_slots(row, tbl->cols.length);
        key::fill_key_slots(*tbl, source.partition_key, source.clustering_key, row.values);
        DynamicArray<U8> buffer;
        if (source.partition.length > 0) {
            TArrayView<const U8> bytes = co_await load_record(tx, source.partition, buffer);
            const U8*            p     = bytes.ptr + sizeof(U64);
            // @note a partition without static cells stores none of the rest
            if (p < bytes.ptr + bytes.length) {
                take_row_cells(p, tbl, now_ms, row, with_elements);
            }
        }
        if (source.row.length == 0) {
            co_return io::RowHeader{};
        }
        const U8* p = (co_await load_record(tx, source.row, buffer)).ptr;
        co_return take_row_cells(p, tbl, now_ms, row, with_elements);
    }

    coroutine::Task<io::RowHeader> read_row_header(pager::ReadHandle tx, const RowSource& source) {
        if (source.row.length == 0) {
            co_return io::RowHeader{};
        }
        const U8* p = (co_await load_record_head(tx, source.row)).ptr;
        co_return io::take_row_header(p);
    }

    coroutine::Task<RowSource> find_row(pager::ReadHandle tx, const schema::Table& tbl, KeyView partition_key, KeyView clustering_key) {
        auto         partitions = schema::partition_btree(tbl, tx);
        StoredRecord partition  = co_await find_record(partitions, partition_key);
        if (partition.length == 0) {
            co_return RowSource{};
        }
        if (!schema::has_clustering_keys(tbl)) {
            co_return RowSource{.partition_key = partition_key, .row = partition};
        }
        RowSource source{.partition_key = partition_key, .clustering_key = clustering_key, .partition = partition};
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

    void write_row_cells(DynamicArray<U8>& out, const schema::Table* tbl, const cells::Row& row, const io::RowHeader& header, bool (*stored)(const schema::Table*, U64)) {
        auto write_fn  = io::sync_buffer_writer(out);
        auto write     = io::to_writer(write_fn);
        auto is_stored = [&](U64 idx) {
            return idx < row.cells.length && cells::is_written(row.cells[idx]) && stored(tbl, idx);
        };
        io::write_row_header(write, header);
        io::write_column_mask(write, io::to_checker(is_stored), tbl->cols.length);
        for (U64 ci = 0; ci < tbl->cols.length; ci++) {
            if (is_stored(ci) && type::is_multi_cell(tbl->cols[ci].type)) {
                cells::append_elements(out, row.elements[ci], tbl->cols[ci].type);
            } else if (is_stored(ci)) {
                cells::CellHeader cell = row.cells[ci];
                bool              live = !cells::is_tombstone(cell);
                cell.flags             = U8((cell.flags & ~cells::CELL_EMPTY) | (live && type_matches_tag<Empty>(row.values[ci]) ? cells::CELL_EMPTY : 0));
                io::write_cell_header(write, cell);
                if (cells::has_stored_value(cell)) {
                    io::write_column_value(out, row.values[ci], tbl->cols[ci].type);
                }
            }
        }
    }

    DynamicArray<U8> encode_row(const schema::Table* tbl, const cells::Row& row, const io::RowHeader& header) {
        DynamicArray<U8> out;
        write_row_cells(out, tbl, row, header, is_regular_slot);
        return out;
    }

    DynamicArray<U8> encode_partition(const schema::Table* tbl, U64 clustering_page, const cells::Row& row) {
        DynamicArray<U8> out;
        resize(out, sizeof(clustering_page));
        os::memory_copy(out.ptr, &clustering_page, sizeof(clustering_page));
        bool any_static = false;
        // @note a dropped column keeps the cells written after its drop
        for (U64 slot = 0; slot < tbl->cols.length; slot++) {
            any_static = any_static || (is_static_slot(tbl, slot) && cells::is_written(row.cells[slot]));
        }
        if (any_static) {
            write_row_cells(out, tbl, row, io::RowHeader{}, is_static_slot);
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
            start.partition_it = co_await btree::find_it<StoredRecord, SearchStrategy::RequireEquality>(start.partition_btree, partitions.begin);
        } else if (!partitions.has_begin) {
            start.partition_it = co_await btree::begin<StoredRecord>(start.partition_btree);
        } else if (partitions.begin_inclusive) {
            start.partition_it = co_await btree::find_it<StoredRecord, SearchStrategy::FirstGreaterEqual>(start.partition_btree, partitions.begin);
        } else {
            start.partition_it = co_await btree::find_it<StoredRecord, SearchStrategy::FirstGreater>(start.partition_btree, partitions.begin);
        }
        assert_true(partitions.is_equality || !partitions.has_end, "partitions are read by name or to the last");
        co_await find_first_row(start, stop);
        co_return RowRange{move(start), move(stop)};
    }
}
