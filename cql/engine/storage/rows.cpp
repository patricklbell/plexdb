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
import cql.language.types;

using namespace cql::column_types;

namespace cql::engine {
    coroutine::Task<void> drain_columns(const schema::Table* tbl, ColumnIterator& col_it, DynamicArray<ColumnValue>& values, DynamicArray<bool>& present, DynamicArray<cells::CellHeader>* out_cells, DynamicArray<cells::Elements>* out_elements) {
        resize(values, tbl->cols.length);
        resize(present, tbl->cols.length);
        if (out_cells != nullptr) {
            resize(*out_cells, tbl->cols.length);
        }
        ColumnIterator col_end{};
        U64            ci = 0;
        while (col_it != col_end && ci < tbl->cols.length) {
            ColumnValue val = co_await col_it.deref();
            present[ci]     = !type_matches_tag<Null>(val);
            values[ci]      = move(val);
            if (out_cells != nullptr) {
                (*out_cells)[ci] = col_it.current_cell;
            }
            if (out_elements != nullptr && col_it.current_elements.length > 0) {
                (*out_elements)[ci] = cells::decode_elements(col_it.current_elements.ptr, tbl->cols[ci].type);
            }
            co_await col_it.advance();
            ++ci;
        }
        // Columns the iterator never reached are still default-constructed (invalid) slots.
        for (U64 j = ci; j < tbl->cols.length; j++) {
            present[j] = false;
            values[j]  = ColumnValue{Null{}};
            if (out_cells != nullptr) {
                (*out_cells)[j] = {};
            }
        }
    }

    coroutine::Task<void> read_row_into(
        pager::ReadHandle tx, const schema::Table* tbl, U64 page_idx, U64 static_page_idx,
        DynamicArray<ColumnValue>& values, DynamicArray<bool>& present,
        io::RowHeader* out_header, DynamicArray<cells::CellHeader>* out_cells,
        TArrayView<const U8, U16> ck_bytes, DynamicArray<cells::Elements>* out_elements
    ) {
        resize(values, tbl->cols.length);
        resize(present, tbl->cols.length);
        if (out_header != nullptr) {
            *out_header = {};
        }
        if (out_cells != nullptr) {
            resize(*out_cells, tbl->cols.length);
        }
        if (page_idx == 0 && static_page_idx == 0) {
            for (U64 i = 0; i < tbl->cols.length; i++) {
                present[i] = false;
                values[i]  = ColumnValue{Null{}};
                if (out_cells != nullptr) {
                    (*out_cells)[i] = {};
                }
            }
            co_return;
        }
        ColumnIterator col_it;
        co_await load(col_it, tx, tbl, page_idx, static_page_idx, ck_bytes);
        if (out_header != nullptr) {
            *out_header = col_it.header;
        }
        co_await drain_columns(tbl, col_it, values, present, out_cells, out_elements);
    }

    coroutine::Task<cells::Row> read_row_cells(pager::ReadHandle tx, const schema::Table* tbl, U64 page_idx, U64 static_page_idx, TArrayView<const U8, U16> ck_bytes) {
        cells::Row         row = cells::empty_row(tbl->cols.length);
        DynamicArray<bool> present;
        io::RowHeader      header;
        co_await read_row_into(tx, tbl, page_idx, static_page_idx, row.values, present, &header, &row.cells, ck_bytes, &row.elements);
        row.marker   = header.marker;
        row.deletion = header.deletion;
        co_return row;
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

    coroutine::Task<RowRange> create_table_range_it(pager::ReadHandle tx, schema::Table* tbl, const RowLocator& locator) {
        auto copy_ck_bounds = [&](RowIterator& it) {
            it.ck                 = locator.ck;
            it.reverse_clustering = locator.reverse_clustering;
        };

        RowIterator start_it, stop_it;
        bool        has_ck_bounds = locator.ck.has_begin || locator.ck.has_end;

        if (locator.pk.is_equality) {
            start_it = co_await create_table_eq_it(tx, tbl, locator.pk.begin);
            stop_it  = create_table_end_it(tx, tbl);
            if (start_it != stop_it) {
                stop_it = co_await create_table_le_it(tx, tbl, locator.pk.begin);
            }
        } else {
            if (locator.pk.has_begin) {
                if (locator.pk.begin_inclusive) {
                    start_it = co_await create_table_ge_it(tx, tbl, locator.pk.begin);
                } else {
                    start_it = co_await create_table_gt_it(tx, tbl, locator.pk.begin);
                }
            } else {
                start_it = co_await create_table_begin_it(tx, tbl);
            }
            if (locator.pk.has_end) {
                if (locator.pk.end_inclusive) {
                    stop_it = co_await create_table_le_it(tx, tbl, locator.pk.end);
                } else {
                    stop_it = co_await create_table_lt_it(tx, tbl, locator.pk.end);
                }
            } else {
                stop_it = create_table_end_it(tx, tbl);
            }
        }

        // reverse_clustering re-runs setup with the reverse path even when there are no
        // explicit CK bounds (clustering_it must start at the last key, not the first).
        if (has_ck_bounds || locator.reverse_clustering) {
            copy_ck_bounds(start_it);
            co_await apply_ck_bounds_on_clustering(start_it);
            co_await advance_past_empty_ck_partitions(start_it, stop_it);
        }

        co_return RowRange{move(start_it), move(stop_it)};
    }

}
