module cql.engine.storage.row_format;

import plexdb.os;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.engine.storage.io.codec;
import cql.language.codec;
import cql.language.types;

namespace cql::io {
    bool row_is_expired(const RowHeader& h, S64 now_ms) {
        return (h.flags & ROW_EXPIRES) != 0 && h.expiry_ms <= now_ms;
    }

    RowHeader make_row_header(const cells::Row& row, cells::Liveness liveness) {
        RowHeader h{.flags = 0, .expiry_ms = liveness.expiry_ms, .marker = row.marker, .deletion = row.deletion};
        h.flags |= liveness.live && liveness.expiry_ms != 0 ? ROW_EXPIRES : 0;
        h.flags |= cells::is_written(row.marker) ? ROW_HAS_MARKER : 0;
        h.flags |= cells::is_written(row.marker) && row.marker.expiry_ms != 0 ? ROW_MARKER_EXPIRES : 0;
        h.flags |= cells::is_written(row.deletion) ? ROW_HAS_DELETION : 0;
        return h;
    }
}

namespace cql::engine {
    constexpr U64 MASK_WORD_BITS = 8 * sizeof(U64);

    // ========================================================================
    // header
    // ========================================================================
    static U64 header_size(U8 flags) {
        U64 fields = 0;
        fields += (flags & io::ROW_EXPIRES) != 0;
        fields += (flags & io::ROW_HAS_MARKER) != 0;
        fields += (flags & io::ROW_MARKER_EXPIRES) != 0;
        fields += (flags & io::ROW_HAS_DELETION) != 0 ? 2 : 0;
        return sizeof(U8) + fields * sizeof(S64);
    }

    static void put_header(DynamicArray<U8>& out, const io::RowHeader& h) {
        put(out, h.flags);
        if ((h.flags & io::ROW_EXPIRES) != 0) {
            put(out, h.expiry_ms);
        }
        if ((h.flags & io::ROW_HAS_MARKER) != 0) {
            put(out, h.marker.ts_us);
        }
        if ((h.flags & io::ROW_MARKER_EXPIRES) != 0) {
            put(out, h.marker.expiry_ms);
        }
        if ((h.flags & io::ROW_HAS_DELETION) != 0) {
            cells::put_deletion(out, h.deletion);
        }
    }

    static io::RowHeader take_header(ByteReader& r) {
        io::RowHeader h{.flags = take<U8>(r), .expiry_ms = 0, .marker = {}, .deletion = {}};
        if ((h.flags & io::ROW_EXPIRES) != 0) {
            h.expiry_ms = take<S64>(r);
        }
        if ((h.flags & io::ROW_HAS_MARKER) != 0) {
            h.marker.ts_us = take<S64>(r);
        }
        if ((h.flags & io::ROW_MARKER_EXPIRES) != 0) {
            h.marker.expiry_ms = take<S64>(r);
        }
        if ((h.flags & io::ROW_HAS_DELETION) != 0) {
            h.deletion = cells::take_deletion(r);
        }
        return h;
    }

    // ========================================================================
    // mask
    // ========================================================================
    static U64 mask_size(U64 column_count) {
        return ceil_div(column_count, MASK_WORD_BITS) * sizeof(U64);
    }

    static bool is_set(TArrayView<const U8> mask, U64 slot) {
        U64 word = os::memory_cast<U64>(mask.ptr + slot / MASK_WORD_BITS * sizeof(U64));
        return (word & (1_u64 << (slot % MASK_WORD_BITS))) != 0;
    }

    // ========================================================================
    // read
    // ========================================================================
    Optional<RowParts> split_row(ByteReader stored, const schema::Table* tbl, RowPlace place) {
        RowParts parts;
        bool     has_key = place == RowPlace::StaticBlob || (place == RowPlace::RowBlob && !schema::has_clustering_keys(*tbl));
        if (has_key) {
            parts.key = stored;
            for (U64 slot : tbl->partition_key_col_indices) {
                if (!codec::try_take_stored(stored, tbl->cols[slot].type)) {
                    return {};
                }
            }
            parts.key.end = stored.ptr;
        }
        if (place == RowPlace::StaticBlob && remaining(stored) == 0) {
            return parts;
        }
        if (remaining(stored) == 0 || remaining(stored) < header_size(*stored.ptr) + sizeof(U64)) {
            return {};
        }
        parts.header       = take_header(stored);
        parts.column_count = take<U64>(stored);
        // @note a row stores only the columns the table had when it was written
        assert_true_always(parts.column_count <= tbl->cols.length, "a stored row has more columns than its table");
        if (remaining(stored) < mask_size(parts.column_count)) {
            return {};
        }
        parts.mask  = take_bytes(stored, mask_size(parts.column_count));
        parts.cells = stored;
        return parts;
    }

    static U8 uses_of(SlotReads reads, U64 slot) {
        return reads.uses.length == 0 ? U8(SLOT_VALUE) : reads.uses[slot];
    }

    bool is_used(SlotReads reads, U64 slot) {
        return uses_of(reads, slot) != 0;
    }

    bool is_stored(const RowParts& parts, U64 slot) {
        return slot < parts.column_count && is_set(parts.mask, slot);
    }

    void skip_cell(ByteReader& r, const type::Type& type) {
        if (type::is_multi_cell(type)) {
            cells::take_elements(r);
        } else if (cells::has_stored_value(cells::take_cell_header(r))) {
            codec::take_stored(r, type);
        }
    }

    static void read_stored(TArrayView<const U8> stored, const type::Type& type, SlotReads reads, U64 slot, cells::Row& row) {
        U8 uses = uses_of(reads, slot);
        if ((uses & SLOT_VALUE) != 0) {
            row.values[slot] = codec::decode_stored(stored.ptr, stored.length, type);
        }
        if ((uses & SLOT_BODY) != 0) {
            reads.bodies[slot] = codec::stored_body(stored, type);
        }
    }

    void take_key_columns(ByteReader key, const schema::Table* tbl, const DynamicArray<U64>& columns, SlotReads reads, cells::Row& row) {
        for (U64 i = 0; i < columns.length && remaining(key) > 0; i++) {
            const type::Type& type = tbl->cols[columns[i]].type;
            read_stored(codec::take_stored(key, type), type, reads, columns[i], row);
        }
    }

    static void take_elements(ByteReader& r, const type::Type& type, S64 now_ms, bool with_elements, U64 slot, cells::Row& row) {
        ByteReader stored = cells::take_elements(r);
        if (with_elements) {
            cells::set_elements(row, slot, cells::decode_elements(stored, type), type, now_ms);
            return;
        }
        cells::Assembled assembled = cells::assemble_stored_elements(stored, type, now_ms);
        row.cells[slot]            = assembled.cell;
        row.values[slot]           = move(assembled.value);
    }

    static void take_cell(ByteReader& r, const type::Type& type, S64 now_ms, SlotReads reads, U64 slot, cells::Row& row) {
        cells::CellHeader    cell = cells::take_cell_header(r);
        TArrayView<const U8> value{nullptr, 0};
        if (cells::has_stored_value(cell)) {
            value = codec::take_stored(r, type);
        }
        row.cells[slot] = cell;
        if (!cells::is_live(cell, now_ms)) {
            return;
        }
        if (cells::has_stored_value(cell)) {
            read_stored(value, type, reads, slot, row);
        } else {
            row.values[slot] = ColumnValue{Empty{}};
        }
    }

    void take_cells(RowParts& parts, const schema::Table* tbl, S64 now_ms, bool with_elements, SlotReads reads, cells::Row& row) {
        row.marker   = parts.header.marker;
        row.deletion = parts.header.deletion;
        for (U64 slot = 0; slot < parts.column_count; slot++) {
            if (!is_stored(parts, slot)) {
                continue;
            }
            const type::Type& type = tbl->cols[slot].type;
            if (!is_used(reads, slot)) {
                skip_cell(parts.cells, type);
            } else if (type::is_multi_cell(type)) {
                take_elements(parts.cells, type, now_ms, with_elements, slot, row);
            } else {
                take_cell(parts.cells, type, now_ms, reads, slot, row);
            }
        }
    }

    // ========================================================================
    // write
    // ========================================================================
    void put_partition_key(DynamicArray<U8>& out, const schema::Table* tbl, const DynamicArray<ColumnValue>& values) {
        for (U64 slot : tbl->partition_key_col_indices) {
            assert_true(slot < values.length && !type_matches_tag<Null>(values[slot]), "a stored partition key needs all its columns");
            io::write_column_value(out, values[slot], tbl->cols[slot].type);
        }
    }

    static void put_cell(DynamicArray<U8>& out, cells::CellHeader cell, const ColumnValue& value, const type::Type& type) {
        bool is_empty = !cells::is_tombstone(cell) && type_matches_tag<Empty>(value);
        cell.flags    = U8((cell.flags & ~cells::CELL_EMPTY) | (is_empty ? cells::CELL_EMPTY : 0));
        cells::put_cell_header(out, cell);
        if (cells::has_stored_value(cell)) {
            io::write_column_value(out, value, type);
        }
    }

    void put_row(DynamicArray<U8>& out, const schema::Table* tbl, const cells::Row& row, const io::RowHeader& header, bool (*stored)(const schema::Table*, U64)) {
        U64  column_count = tbl->cols.length;
        auto is_stored    = [&](U64 slot) {
            return slot < row.cells.length && cells::is_written(row.cells[slot]) && stored(tbl, slot);
        };
        put_header(out, header);
        put(out, column_count);
        for (U64 first = 0; first < column_count; first += MASK_WORD_BITS) {
            U64 word = 0;
            for (U64 slot = first; slot < min(first + MASK_WORD_BITS, column_count); slot++) {
                word |= U64(is_stored(slot)) << (slot - first);
            }
            put(out, word);
        }
        for (U64 slot = 0; slot < column_count; slot++) {
            if (!is_stored(slot)) {
                continue;
            }
            const type::Type& type = tbl->cols[slot].type;
            if (type::is_multi_cell(type)) {
                cells::append_elements(out, row.elements[slot], type);
            } else {
                put_cell(out, row.cells[slot], row.values[slot], type);
            }
        }
    }
}
