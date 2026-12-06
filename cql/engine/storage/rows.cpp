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
    coroutine::Task<void> drain_columns(const schema::Table* tbl, ColumnIterator& col_it, DynamicArray<ColumnValue>& col_values, DynamicArray<bool>& col_present, DynamicArray<Optional<io::CellMetadata>>* out_cell_meta) {
        resize(col_values, tbl->cols.length);
        resize(col_present, tbl->cols.length);
        if (out_cell_meta != nullptr) {
            resize(*out_cell_meta, tbl->cols.length);
        }
        ColumnIterator col_end{};
        U64            ci = 0;
        while (col_it != col_end && ci < tbl->cols.length) {
            ColumnValue val = co_await col_it.deref();
            col_present[ci] = !type_matches_tag<Null>(val);
            col_values[ci]  = move(val);
            if (out_cell_meta != nullptr) {
                (*out_cell_meta)[ci] = (col_present[ci] && col_it.current_cell_metadata.flags != 0) ? Optional<io::CellMetadata>{col_it.current_cell_metadata} : Optional<io::CellMetadata>{};
            }
            co_await col_it.advance();
            ++ci;
        }
        // Columns the iterator never reached are still default-constructed (invalid) slots.
        for (U64 j = ci; j < tbl->cols.length; j++) {
            col_present[j] = false;
            col_values[j]  = ColumnValue{Null{}};
            if (out_cell_meta != nullptr) {
                (*out_cell_meta)[j] = {};
            }
        }
    }

    coroutine::Task<void> read_row_into(
        pager::ReadHandle tx, const schema::Table* tbl, U64 page_idx, U64 static_page_idx,
        DynamicArray<ColumnValue>& col_values, DynamicArray<bool>& col_present,
        io::RowMetadata* out_metadata, DynamicArray<Optional<io::CellMetadata>>* out_cell_meta,
        TArrayView<const U8, U16> ck_bytes
    ) {
        resize(col_values, tbl->cols.length);
        resize(col_present, tbl->cols.length);
        if (out_metadata != nullptr) {
            *out_metadata = {};
        }
        if (out_cell_meta != nullptr) {
            resize(*out_cell_meta, tbl->cols.length);
        }
        if (page_idx == 0 && static_page_idx == 0) {
            co_return;
        }
        ColumnIterator col_it;
        co_await load(col_it, tx, tbl, page_idx, static_page_idx, ck_bytes);
        if (out_metadata != nullptr) {
            *out_metadata = col_it.metadata;
        }
        co_await drain_columns(tbl, col_it, col_values, col_present, out_cell_meta);
    }

    RowMarker existing_marker(const io::RowMetadata& m, bool row_exists) {
        if (!row_exists || (m.flags & io::ROW_FLAG_NO_MARKER) != 0) {
            return {};
        }
        if ((m.flags & io::ROW_FLAG_MARKER_TTL) != 0) {
            return {.present = true, .expiry_unix_ms = m.marker_expiry_unix_ms};
        }
        // @note rows written before markers were tracked carry an INSERT TTL only as the row TTL
        if (io::row_has_ttl(m)) {
            return {.present = true, .expiry_unix_ms = m.expiry_unix_ms};
        }
        return {.present = true};
    }

    static bool is_regular_column(const schema::Table* tbl, U64 ci) {
        const schema::Column& c = tbl->cols[ci];
        return !c.is_static && !c.dropped && c.key_kind == schema::KeyKind::None;
    }

    Optional<io::RowMetadata> recompute_row_metadata(const schema::Table* tbl, const DynamicArray<bool>& col_present, const DynamicArray<Optional<io::CellMetadata>>& cell_meta, const RowMarker& marker) {
        bool any_cell   = false;
        bool forever    = marker.present && !marker.expiry_unix_ms;
        S64  max_expiry = marker.present && marker.expiry_unix_ms ? *marker.expiry_unix_ms : MIN_S64;
        for (U64 ci = 0; ci < tbl->cols.length; ci++) {
            if (!is_regular_column(tbl, ci) || ci >= col_present.length || !col_present[ci]) {
                continue;
            }
            any_cell = true;
            if (ci < cell_meta.length && cell_meta[ci] && io::cell_has_ttl(*cell_meta[ci])) {
                max_expiry = max(max_expiry, cell_meta[ci]->expiry_unix_ms);
            } else {
                forever = true;
            }
        }
        if (!marker.present && !any_cell) {
            return {};
        }
        io::RowMetadata m{};
        if (!marker.present) {
            m.flags |= io::ROW_FLAG_NO_MARKER;
        }
        if (marker.present && marker.expiry_unix_ms) {
            m.flags |= io::ROW_FLAG_MARKER_TTL;
            m.marker_expiry_unix_ms = *marker.expiry_unix_ms;
        }
        if (!forever) {
            m.flags |= io::ROW_FLAG_HAS_TTL;
            m.expiry_unix_ms = max_expiry;
        }
        return m;
    }

    bool any_static_cell(const schema::Table* tbl, const DynamicArray<bool>& col_present) {
        for (U64 si : tbl->static_col_indices) {
            if (!tbl->cols[si].dropped && si < col_present.length && col_present[si]) {
                return true;
            }
        }
        return false;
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

    void write_pk_preamble(io::Writer write, const schema::Table* tbl, const DynamicArray<ColumnValue>& col_values, const DynamicArray<bool>& col_present) {
        for (U64 pk_ci : tbl->partition_key_col_indices) {
            assert_true(pk_ci < col_present.length && col_present[pk_ci], "partition-key columns must already be populated to write the pk preamble");
            io::write_column_value(write, col_values[pk_ci], tbl->cols[pk_ci].type);
        }
    }

    coroutine::Task<U64> write_row_blob(pager::WriteHandle tx, const schema::Table* tbl, const DynamicArray<ColumnValue>& col_values, const DynamicArray<bool>& col_present, const DynamicArray<Optional<io::CellMetadata>>& cell_meta, const io::RowMetadata& metadata, U64 existing_page) {
        DynamicArray<U8> buf;
        auto             write_fn = io::sync_buffer_writer(buf);
        auto             write    = io::to_writer(write_fn);
        // @note tables without a clustering key have exactly one row blob per partition
        // and can never have static columns, so there's no reason to also maintain a
        // separate per-partition static page just to hold the pk preamble — prepend it
        // here instead (avoids doubling page-allocation count for such tables).
        if (!schema::has_clustering_keys(*tbl)) {
            write_pk_preamble(write, tbl, col_values, col_present);
        }
        auto is_active = [&](U64 idx) {
            return idx < col_present.length && col_present[idx] && is_regular_column(tbl, idx);
        };
        auto has_cell_meta = [&](U64 idx) {
            return is_active(idx) && idx < cell_meta.length && cell_meta[idx].has_value();
        };
        io::write_row_metadata(write, metadata);
        io::write_column_mask(write, io::to_checker(is_active), tbl->cols.length);
        io::write_mask_bits(write, io::to_checker(has_cell_meta), tbl->cols.length);
        for (U64 ci = 0; ci < tbl->cols.length; ci++) {
            if (is_active(ci)) {
                if (has_cell_meta(ci)) {
                    io::write_cell_metadata(write, *cell_meta[ci]);
                }
                io::write_column_value(write, col_values[ci], tbl->cols[ci].type);
            }
        }
        co_return co_await write_blob_in_place(tx, existing_page, buf.ptr, buf.length);
    }

    coroutine::Task<bool> rewrite_static(pager::WriteHandle tx, schema::PartitionEntry& entry, const schema::Table* tbl, const DynamicArray<ColumnValue>& col_values, const DynamicArray<bool>& col_present, const DynamicArray<Optional<io::CellMetadata>>& cell_meta) {
        bool any_static = false;
        for (U64 si : tbl->static_col_indices) {
            if (si < col_present.length && col_present[si]) {
                any_static = true;
                break;
            }
        }

        DynamicArray<U8> buf;
        auto             write_fn = io::sync_buffer_writer(buf);
        auto             write    = io::to_writer(write_fn);
        write_pk_preamble(write, tbl, col_values, col_present);

        if (any_static) {
            auto is_active = [&](U64 idx) {
                return idx < col_present.length && col_present[idx] && tbl->cols[idx].is_static && !tbl->cols[idx].dropped;
            };
            auto has_cell_meta = [&](U64 idx) {
                return is_active(idx) && idx < cell_meta.length && cell_meta[idx].has_value();
            };
            // @note static blobs never carry row-level TTL but the header is always present for uniform reading.
            io::write_row_metadata(write, io::RowMetadata{});
            io::write_column_mask(write, io::to_checker(is_active), tbl->cols.length);
            io::write_mask_bits(write, io::to_checker(has_cell_meta), tbl->cols.length);
            for (U64 ci = 0; ci < tbl->cols.length; ci++) {
                if (is_active(ci)) {
                    if (has_cell_meta(ci)) {
                        io::write_cell_metadata(write, *cell_meta[ci]);
                    }
                    io::write_column_value(write, col_values[ci], tbl->cols[ci].type);
                }
            }
        }

        entry.static_page = co_await write_blob_in_place(tx, entry.static_page, buf.ptr, buf.length);
        co_return any_static;
    }

    coroutine::Task<RowRange> create_table_range_it(pager::ReadHandle tx, schema::Table* tbl, const planner::RowLocator& locator) {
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

    coroutine::Task<void> remove_partition_if_empty(pager::WriteHandle tx, const schema::Table* tbl, TArrayView<const U8, U16> pk_bytes, const schema::PartitionEntry& entry) {
        schema::ClusteringBTree ck_btree{
            tx, entry.data_page,
            schema::make_clustering_key_policy(*tbl), btree::FixedValuePolicy<sizeof(U64)>{}
        };
        auto ck_begin_it = co_await btree::begin<U64>(ck_btree);
        if (ck_begin_it != btree::end<U64>(ck_btree)) {
            co_return;
        }
        if (entry.static_page != 0) {
            DynamicArray<ColumnValue> sc_vals;
            DynamicArray<bool>        sc_present;
            co_await read_row_into(tx, tbl, 0, entry.static_page, sc_vals, sc_present);
            if (any_static_cell(tbl, sc_present)) {
                co_return;
            }
            blob::BlobDynamicPaged<pager::WriteHandle> static_blob;
            co_await blob::load(static_blob, tx, entry.static_page);
            co_await blob::remove(static_blob);
        }
        auto partitions = schema::partition_btree(*tbl, tx);
        co_await btree::remove(partitions, pk_bytes);
    }
}
