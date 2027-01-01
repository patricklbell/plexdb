module;
#include <coroutine>
#include <cstring>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.storage.rows;

import plexdb.blob;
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

    static io::RowHeader take_row(ByteReader stored, const schema::Table* tbl, S64 now_ms, bool with_elements, SlotReads reads, cells::Row& row) {
        RowParts parts = split_row(stored, tbl);
        take_cells(parts, tbl, now_ms, with_elements, reads, row);
        return parts.header;
    }

    static ByteReader reader_of(KeyView key) {
        return plexdb::reader_of({key.ptr, key.length});
    }

    // The bytes of the record in the blob at `page`, which holds a row from `row_at` on. Where it is longer
    // than a page, `buffer` holds them, and those of values that are not used are unspecified.
    static coroutine::Task<TArrayView<const U8>> read_used_pages(
        pager::ReadHandle tx, U64 page, U64 row_at, const schema::Table* tbl, SlotReads reads, DynamicArray<U8>& buffer
    ) {
        blob::Head first = co_await blob::head(tx, page);
        if (first.bytes.length == first.size_bytes) {
            co_return first.bytes;
        }
        blob::ForwardReader reader;
        co_await blob::open(reader, tx, page, buffer);
        co_await blob::read(reader, 0, min(row_at + max_bytes_before_cells(tbl), buffer.length));
        RowParts parts = split_row({.ptr = buffer.ptr + row_at, .end = buffer.ptr + buffer.length}, tbl);
        U64      at    = U64(parts.cells.ptr - buffer.ptr);
        for (U64 slot = 0; slot < parts.column_count; slot++) {
            if (!is_stored(parts, slot)) {
                continue;
            }
            co_await blob::read(reader, at, min(at + CELL_HEAD_BYTES, buffer.length));
            ByteReader cell{.ptr = buffer.ptr + at, .end = buffer.ptr + buffer.length};
            skip_cell(cell, tbl->cols[slot].type);
            U64 end = U64(cell.ptr - buffer.ptr);
            if (is_used(reads, slot)) {
                co_await blob::read(reader, at, end);
            }
            at = end;
        }
        co_return TArrayView<const U8>(buffer.ptr, buffer.length);
    }

    static coroutine::Task<TArrayView<const U8>> read_used(
        pager::ReadHandle tx, StoredRecord stored, U64 row_at, const schema::Table* tbl, SlotReads reads, DynamicArray<U8>& buffer
    ) {
        U64 page = blob_page(stored);
        if (page == 0 || reads.uses.length == 0) {
            return load_record(tx, stored, buffer);
        }
        return read_used_pages(tx, page, row_at, tbl, reads, buffer);
    }

    static coroutine::Task<io::RowHeader> read_row_into(
        pager::ReadHandle tx, const schema::Table* tbl, RowSource source, S64 now_ms, bool with_elements, SlotReads reads, cells::Row& row, RowBuffers& buffers
    ) {
        clear_slots(row, tbl->cols.length);
        for (TArrayView<const U8>& body : reads.bodies) {
            body = {nullptr, 0};
        }
        take_key_columns(reader_of(source.partition_columns), tbl, tbl->partition_key_col_indices, reads, row);
        take_key_columns(reader_of(source.clustering_key), tbl, tbl->clustering_key_col_indices, reads, row);
        if (source.partition.length > 0) {
            // a static row follows the clustering tree's page
            constexpr U64 STATIC_ROW_AT = sizeof(U64);
            ByteReader    partition     = plexdb::reader_of(co_await read_used(tx, source.partition, STATIC_ROW_AT, tbl, reads, buffers.partition));
            take_bytes(partition, STATIC_ROW_AT);
            if (remaining(partition) > 0) {
                take_row(partition, tbl, now_ms, with_elements, reads, row);
            }
        }
        if (source.row.length == 0) {
            co_return io::RowHeader{};
        }
        co_return take_row(plexdb::reader_of(co_await read_used(tx, source.row, 0, tbl, reads, buffers.row)), tbl, now_ms, with_elements, reads, row);
    }

    coroutine::Task<io::RowHeader> read_row(
        pager::ReadHandle tx, const schema::Table* tbl, const RowSource& source, S64 now_ms, cells::Row& row, bool with_elements
    ) {
        RowBuffers buffers;
        co_return co_await read_row_into(tx, tbl, source, now_ms, with_elements, {}, row, buffers);
    }

    coroutine::Task<io::RowHeader> read_row_slots(
        pager::ReadHandle tx, const schema::Table* tbl, const RowSource& source, S64 now_ms, SlotReads reads, cells::Row& row, RowBuffers& buffers
    ) {
        return read_row_into(tx, tbl, source, now_ms, false, reads, row, buffers);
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
