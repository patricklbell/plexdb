module;
#include <coroutine>
#include <cstring>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.storage.rows;

import plexdb.blob;
import plexdb.btree;
import plexdb.btree.types;
import plexdb.os;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;
import plexdb.dynamic.containers;

import cql.engine.storage.key;
import cql.engine.storage.partition_tree;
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

    static void take_pk_preamble(const U8*& p, const schema::Table* tbl, cells::Row& row) {
        for (U64 slot : tbl->partition_key_col_indices) {
            row.values[slot] = take_value(p, tbl->cols[slot].type);
        }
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
        pager::ReadHandle tx, const schema::Table* tbl, const RowLocation& at, S64 now_ms, cells::Row& row, bool with_elements
    ) {
        clear_slots(row, tbl->cols.length);
        DynamicArray<ColumnValue> clustering = key::decode_clustering(*tbl, at.clustering);
        for (U64 i = 0; i < clustering.length; i++) {
            row.values[tbl->clustering_key_col_indices[i]] = move(clustering[i]);
        }
        DynamicArray<U8> buffer;
        if (at.static_page != 0) {
            TArrayView<const U8> bytes = co_await blob::read_all(tx, at.static_page, buffer);
            const U8*            p     = bytes.ptr;
            take_pk_preamble(p, tbl, row);
            // @note a partition without static cells stores only its key
            if (p < bytes.ptr + bytes.length) {
                take_row_cells(p, tbl, now_ms, row, with_elements);
            }
        }
        if (at.row_page == 0) {
            co_return io::RowHeader{};
        }
        TArrayView<const U8> bytes = co_await blob::read_all(tx, at.row_page, buffer);
        const U8*            p     = bytes.ptr;
        if (!schema::has_clustering_keys(*tbl)) {
            take_pk_preamble(p, tbl, row);
        }
        co_return take_row_cells(p, tbl, now_ms, row, with_elements);
    }

    // whether the start of a row's blob reaches past its header, which follows any partition key
    static bool holds_row_header(TArrayView<const U8> bytes, const schema::Table* tbl) {
        U64 offset = 0;
        if (!schema::has_clustering_keys(*tbl)) {
            for (U64 slot : tbl->partition_key_col_indices) {
                if (offset + codec::LENGTH_PREFIX_BYTES > bytes.length) {
                    return false;
                }
                offset += codec::stored_size(bytes.ptr + offset, tbl->cols[slot].type);
            }
        }
        return offset + io::MAX_ROW_HEADER_BYTE_COUNT <= bytes.length;
    }

    coroutine::Task<io::RowHeader> read_row_header(pager::ReadHandle tx, const schema::Table* tbl, const RowLocation& at) {
        if (at.row_page == 0) {
            co_return io::RowHeader{};
        }
        blob::Head           first = co_await blob::head(tx, at.row_page);
        TArrayView<const U8> bytes = first.bytes;
        DynamicArray<U8>     buffer;
        if (bytes.length < first.size_bytes && !holds_row_header(bytes, tbl)) {
            bytes = co_await blob::read_all(tx, at.row_page, buffer);
        }
        const U8* p = bytes.ptr;
        if (!schema::has_clustering_keys(*tbl)) {
            for (U64 slot : tbl->partition_key_col_indices) {
                p += codec::stored_size(p, tbl->cols[slot].type);
            }
        }
        co_return io::take_row_header(p);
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

    coroutine::Task<U64> write_blob_in_place(pager::WriteHandle tx, U64 existing_page, const U8* data, U64 length) {
        if (existing_page == 0) {
            U64                                        page = co_await blob::create_paged_dynamic(tx);
            blob::BlobDynamicPaged<pager::WriteHandle> b;
            co_await blob::load(b, tx, page);
            co_await blob::insert(b, data, length);
            co_return page;
        }
        blob::BlobDynamicPaged<pager::WriteHandle> b;
        co_await blob::load(b, tx, existing_page);
        co_await blob::resize(b, length);
        co_await blob::update(b, data, length, 0);
        co_return existing_page;
    }

    coroutine::Task<void> remove_blob(pager::WriteHandle tx, U64 page) {
        blob::BlobDynamicPaged<pager::WriteHandle> b;
        co_await blob::load(b, tx, page);
        co_await blob::remove(b);
    }

    void write_pk_preamble(DynamicArray<U8>& out, const schema::Table* tbl, const DynamicArray<ColumnValue>& values) {
        for (U64 pk_ci : tbl->partition_key_col_indices) {
            assert_true(pk_ci < values.length && !type_matches_tag<Null>(values[pk_ci]), "partition-key columns must already be populated to write the pk preamble");
            io::write_column_value(out, values[pk_ci], tbl->cols[pk_ci].type);
        }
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

    coroutine::Task<U64> write_row_blob(pager::WriteHandle tx, const schema::Table* tbl, const cells::Row& row, const io::RowHeader& header, U64 existing_page) {
        DynamicArray<U8> buf;
        // @note tables without a clustering key have exactly one row blob per partition and no
        // static columns, so the partition key goes here rather than in a separate static page
        if (!schema::has_clustering_keys(*tbl)) {
            write_pk_preamble(buf, tbl, row.values);
        }
        write_row_cells(buf, tbl, row, header, is_regular_slot);
        co_return co_await write_blob_in_place(tx, existing_page, buf.ptr, buf.length);
    }

    coroutine::Task<void> rewrite_static(pager::WriteHandle tx, schema::PartitionEntry& entry, const schema::Table* tbl, const cells::Row& row) {
        bool any_static = false;
        for (U64 si = 0; si < row.cells.length && si < tbl->cols.length; si++) {
            any_static = any_static || (cells::is_written(row.cells[si]) && is_static_slot(tbl, si));
        }
        DynamicArray<U8> buf;
        write_pk_preamble(buf, tbl, row.values);
        if (any_static) {
            write_row_cells(buf, tbl, row, io::RowHeader{}, is_static_slot);
        }
        entry.static_page = co_await write_blob_in_place(tx, entry.static_page, buf.ptr, buf.length);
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
            start.partition_it = co_await partition_tree::seek<schema::PartitionEntry, SearchStrategy::RequireEquality>(start.partition_btree, *tbl, partitions.begin);
        } else if (!partitions.has_begin) {
            start.partition_it = co_await btree::begin<schema::PartitionEntry>(start.partition_btree);
        } else if (partitions.begin_inclusive) {
            start.partition_it = co_await partition_tree::seek<schema::PartitionEntry, SearchStrategy::FirstGreaterEqual>(start.partition_btree, *tbl, partitions.begin);
        } else {
            start.partition_it = co_await partition_tree::seek<schema::PartitionEntry, SearchStrategy::FirstGreater>(start.partition_btree, *tbl, partitions.begin);
        }
        assert_true(partitions.is_equality || !partitions.has_end, "partitions are read by name or to the last");
        co_await find_first_row(start, stop);
        co_return RowRange{move(start), move(stop)};
    }
}
