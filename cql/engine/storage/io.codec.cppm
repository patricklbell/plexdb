export module cql.engine.storage.io.codec;

export import cql.column_types.io;

import plexdb.base;
import plexdb.tagged_union;
import plexdb.os;
import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;

import cql.language.column_value;
import cql.language.types;
export import cql.engine.storage.cells;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::io {
    constexpr U64 COLUMN_COUNT_BYTE_COUNT = sizeof(U64);
    constexpr U64 MASK_BYTE_COUNT         = sizeof(U64);
    constexpr U64 MASK_BIT_COUNT          = MASK_BYTE_COUNT * 8_u64;

    // The header of every row and static blob. A row's cells follow its column mask, each as its
    // CellHeader and then, unless it is a tombstone, its value.
    enum RowFlags : U8 {
        // Its marker and every live cell expire by expiry_ms.
        ROW_EXPIRES        = 0x01,
        ROW_HAS_MARKER     = 0x02,
        ROW_MARKER_EXPIRES = 0x04,
        ROW_HAS_DELETION   = 0x08,
    };

    // @note the stored fields follow `flags` only when a flag says so
    struct RowHeader {
        U8 flags = 0;
        // Server time the row stops being live. Unused unless ROW_EXPIRES is set.
        S64 expiry_ms = 0;
        // Unwritten unless ROW_HAS_MARKER is set.
        cells::RowMarker marker;
        // Unwritten unless ROW_HAS_DELETION is set.
        cells::Deletion deletion;
    };

    // `flags` and every optional field
    constexpr U64 MAX_ROW_HEADER_BYTE_COUNT = sizeof(U8) + 5 * sizeof(S64);

    bool row_is_expired(const RowHeader& h, S64 now_ms);

    // The header for `row`: its marker and deletion, and when it stops being live.
    RowHeader make_row_header(const cells::Row& row, cells::Liveness liveness);

    void write_row_header(Writer w, const RowHeader& h);
    // reads the header at `p` and moves `p` past it
    RowHeader take_row_header(const U8*& p);

    void              write_cell_header(Writer w, const cells::CellHeader& c);
    cells::CellHeader take_cell_header(const U8*& p);

    // Writes a ceil(column_count/MASK_BIT_COUNT)-word bitmask, one bit per column, set
    // whenever is_set(idx) is true; write_column_mask prefixes it with the column count.
    void write_mask_bits(Writer w, ColumnActiveChecker is_set, U64 column_count);

    bool can_write_column_value(const ColumnValue& value, const type::Type& cdtype);
    // appends `value` in its stored form (see cql.language.codec)
    void write_column_value(DynamicArray<U8>& out, const ColumnValue& value, const type::Type& cdtype);
    void write_column_mask(Writer w, ColumnActiveChecker is_active, U64 column_count);
}
