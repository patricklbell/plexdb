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

    // The bytes of the stored row at `page`. Where it is longer than a page, `buffer` holds them, and
    // those of values that are not used are unspecified.
    static coroutine::Task<TArrayView<const U8>> read_used(
        pager::ReadHandle tx, U64 page, RowPlace place, const schema::Table* tbl, SlotReads reads, DynamicArray<U8>& buffer
    ) {
        blob::Head first = co_await blob::head(tx, page);
        if (first.bytes.length == first.size_bytes) {
            co_return first.bytes;
        }
        Optional<RowParts> parts = split_row(reader_of(first.bytes), tbl, place);
        // @note a static row whose key fills the first page looks as if it had no cells
        if (!parts || parts->column_count == 0 || reads.uses.length == 0) {
            co_return co_await blob::read_all(tx, page, buffer);
        }
        blob::ForwardReader reader;
        co_await blob::open(reader, tx, page, buffer);
        co_await blob::read(reader, 0, first.bytes.length);
        U64 at = U64(parts->cells.ptr - first.bytes.ptr);
        for (U64 slot = 0; slot < parts->column_count; slot++) {
            if (!is_stored(*parts, slot)) {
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

    static io::RowHeader take_blob(
        TArrayView<const U8> bytes, RowPlace place, const schema::Table* tbl, S64 now_ms, bool with_elements, SlotReads reads, cells::Row& row
    ) {
        Optional<RowParts> parts = split_row(reader_of(bytes), tbl, place);
        assert_true_always(parts.has_value(), "a stored row is cut short");
        take_key_columns(parts->key, tbl, tbl->partition_key_col_indices, reads, row);
        take_cells(*parts, tbl, now_ms, with_elements, reads, row);
        return parts->header;
    }

    static coroutine::Task<io::RowHeader> read_row_into(
        pager::ReadHandle tx, const schema::Table* tbl, RowLocation at, S64 now_ms, bool with_elements, SlotReads reads, cells::Row& row, RowBuffers& buffers
    ) {
        clear_slots(row, tbl->cols.length);
        for (TArrayView<const U8>& body : reads.bodies) {
            body = {nullptr, 0};
        }
        take_key_columns(reader_of({at.clustering.ptr, at.clustering.length}), tbl, tbl->clustering_key_col_indices, reads, row);
        if (at.static_page != 0) {
            take_blob(co_await read_used(tx, at.static_page, RowPlace::StaticBlob, tbl, reads, buffers.static_cells), RowPlace::StaticBlob, tbl, now_ms, with_elements, reads, row);
        }
        if (at.row_page == 0) {
            co_return io::RowHeader{};
        }
        co_return take_blob(co_await read_used(tx, at.row_page, RowPlace::RowBlob, tbl, reads, buffers.cells), RowPlace::RowBlob, tbl, now_ms, with_elements, reads, row);
    }

    coroutine::Task<io::RowHeader> read_row(
        pager::ReadHandle tx, const schema::Table* tbl, const RowLocation& at, S64 now_ms, cells::Row& row, bool with_elements
    ) {
        RowBuffers buffers;
        co_return co_await read_row_into(tx, tbl, at, now_ms, with_elements, {}, row, buffers);
    }

    coroutine::Task<io::RowHeader> read_row_slots(
        pager::ReadHandle tx, const schema::Table* tbl, const RowLocation& at, S64 now_ms, SlotReads reads, cells::Row& row, RowBuffers& buffers
    ) {
        return read_row_into(tx, tbl, at, now_ms, false, reads, row, buffers);
    }

    coroutine::Task<io::RowHeader> read_row_header(pager::ReadHandle tx, const schema::Table* tbl, const RowLocation& at) {
        if (at.row_page == 0) {
            co_return io::RowHeader{};
        }
        blob::Head         first = co_await blob::head(tx, at.row_page);
        Optional<RowParts> parts = split_row(reader_of(first.bytes), tbl, RowPlace::RowBlob);
        if (!parts) {
            DynamicArray<U8> buffer;
            parts = split_row(reader_of(co_await blob::read_all(tx, at.row_page, buffer)), tbl, RowPlace::RowBlob);
        }
        assert_true_always(parts.has_value(), "a stored row is cut short");
        co_return parts->header;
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

    coroutine::Task<U64> write_row_blob(pager::WriteHandle tx, const schema::Table* tbl, const cells::Row& row, const io::RowHeader& header, U64 existing_page) {
        DynamicArray<U8> buf;
        // @note tables without a clustering key have exactly one row blob per partition and no
        // static columns, so the partition key goes here rather than in a separate static page
        if (!schema::has_clustering_keys(*tbl)) {
            put_partition_key(buf, tbl, row.values);
        }
        put_row(buf, tbl, row, header, is_regular_slot);
        co_return co_await write_blob_in_place(tx, existing_page, buf.ptr, buf.length);
    }

    coroutine::Task<void> rewrite_static(pager::WriteHandle tx, schema::PartitionEntry& entry, const schema::Table* tbl, const cells::Row& row) {
        bool any_static = false;
        for (U64 si = 0; si < row.cells.length && si < tbl->cols.length; si++) {
            any_static = any_static || (cells::is_written(row.cells[si]) && is_static_slot(tbl, si));
        }
        DynamicArray<U8> buf;
        put_partition_key(buf, tbl, row.values);
        if (any_static) {
            put_row(buf, tbl, row, io::RowHeader{}, is_static_slot);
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
