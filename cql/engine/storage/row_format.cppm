export module cql.engine.storage.row_format;

import plexdb.base;
import plexdb.bytes;
import plexdb.dynamic.containers;

import cql.column_types;
import cql.engine.schema;
import cql.language.types;
export import cql.engine.storage.cells;

using namespace plexdb;
using namespace cql::column_types;

// A stored row is, in order:
//   the partition key's columns, where RowPlace says so
//   its RowHeader
//   U64 column count, then a bit per column in U64 words, set for each column stored
//   each stored column: its elements when multi-cell, otherwise its CellHeader and any value
export namespace cql::io {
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

    bool row_is_expired(const RowHeader& h, S64 now_ms);

    // The header for `row`: its marker and deletion, and when it stops being live.
    RowHeader make_row_header(const cells::Row& row, cells::Liveness liveness);
}

export namespace cql::engine {
    enum class RowPlace : U8 {
        RowBlob,         // the partition key comes first when the table has no clustering keys
        StaticBlob,      // the partition key comes first, and nothing follows it without static cells
        DeletionsRecord, // no partition key
    };

    // the parts of a stored row, pointing into it
    struct RowParts {
        ByteReader           key; // the partition key's columns, empty when not stored
        io::RowHeader        header;
        U64                  column_count = 0;
        TArrayView<const U8> mask{nullptr, 0};
        ByteReader           cells; // the stored columns, and whatever comes after the row
    };

    // empty when `stored` ends before the cells start, as the first page of a longer blob may
    Optional<RowParts> split_row(ByteReader stored, const schema::Table* tbl, RowPlace place);

    // what a reader wants of a column, as bits
    enum SlotUse : U8 {
        SLOT_VALUE = 0x01, // its decoded value
        SLOT_BODY  = 0x02, // its native protocol body as stored, which a multi-cell column does not have
    };

    // how to read the columns of a row
    struct SlotReads {
        TArrayView<const U8>             uses{nullptr, 0};   // SlotUse bits per table column; no entries reads every value
        TArrayView<TArrayView<const U8>> bodies{nullptr, 0}; // per table column, set for live SLOT_BODY values
    };

    bool is_used(SlotReads reads, U64 slot);

    // whether the row holds a cell, or elements, for a column
    bool is_stored(const RowParts& parts, U64 slot);
    // moves `r` past the cell or elements it starts with, of which it reads at most CELL_HEAD_BYTES
    constexpr U64 CELL_HEAD_BYTES = sizeof(U8) + 2 * sizeof(S64) + sizeof(U32);
    void          skip_cell(ByteReader& r, const type::Type& type);

    // reads the values of `columns`, or as many as `key` holds, into their slots
    void take_key_columns(ByteReader key, const schema::Table* tbl, const DynamicArray<U64>& columns, SlotReads reads, cells::Row& row);

    // Reads the stored columns into their slots and moves `parts.cells` past them. Cells
    // dead at `now_ms` read as Null and keep their CellHeader. `row.elements` is filled only
    // `with_elements`.
    void take_cells(RowParts& parts, const schema::Table* tbl, S64 now_ms, bool with_elements, SlotReads reads, cells::Row& row);

    void put_partition_key(DynamicArray<U8>& out, const schema::Table* tbl, const DynamicArray<ColumnValue>& values);

    // everything after the partition key, with the cells of `row` in the slots `stored` accepts
    void put_row(DynamicArray<U8>& out, const schema::Table* tbl, const cells::Row& row, const io::RowHeader& header, bool (*stored)(const schema::Table*, U64));
}
