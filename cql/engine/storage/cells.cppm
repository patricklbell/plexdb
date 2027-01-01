export module cql.engine.storage.cells;

import plexdb.base;
import plexdb.bytes;
import plexdb.dynamic.containers;

import cql.language.column_value;
import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

// Last-write-wins state of rows and the rules that reconcile it. Every write and deletion carries
// a timestamp; reconciling two states keeps, part by part, the one with the higher timestamp, so
// it is commutative, associative and idempotent, counters aside. Nothing here reads a clock:
// `now_ms` is an input.
export namespace cql::cells {
    constexpr S64 NO_TIMESTAMP = MIN_S64;

    struct Deletion {
        // Orders the deletion against writes. NO_TIMESTAMP: nothing was deleted.
        S64 ts_us = NO_TIMESTAMP;
        // Server time the deletion was made, which decides when it may be purged.
        S64 deleted_at_ms = 0;
    };

    bool is_written(Deletion d);

    bool deletion_shadows(Deletion d, S64 ts_us);

    Deletion later_deletion(Deletion a, Deletion b);

    enum CellFlags : U8 {
        CELL_TOMBSTONE = 0x01,
        CELL_EXPIRING  = 0x02,
        // a live cell whose value is Empty, which stores no value bytes
        CELL_EMPTY = 0x04,
    };

    // A cell write without its value.
    struct CellHeader {
        // NO_TIMESTAMP: the slot holds no write.
        S64 ts_us = NO_TIMESTAMP;
        // Server time the cell is dead from: when a tombstone was deleted, or when an expiring cell
        // expires. Unused for a live cell without a TTL.
        S64 dead_from_ms = 0;
        // CellFlags. 0: a live cell without a TTL.
        U8 flags = 0;
    };

    bool is_written(const CellHeader& c);
    bool is_tombstone(const CellHeader& c);
    bool is_expiring(const CellHeader& c);
    bool is_live(const CellHeader& c, S64 now_ms);
    // whether value bytes follow the cell's header in a stored row
    bool has_stored_value(const CellHeader& c);

    void       put_deletion(DynamicArray<U8>& out, const Deletion& d);
    Deletion   take_deletion(ByteReader& r);
    void       put_cell_header(DynamicArray<U8>& out, const CellHeader& c);
    CellHeader take_cell_header(ByteReader& r);

    CellHeader live_cell(S64 ts_us, S64 expiry_ms = 0);
    CellHeader tombstone_cell(S64 ts_us, S64 now_ms);

    // The primary-key liveness an INSERT writes: it keeps a row alive with no other live cell.
    struct RowMarker {
        // NO_TIMESTAMP: no INSERT wrote the row.
        S64 ts_us = NO_TIMESTAMP;
        // Server time the marker expires. 0: never.
        S64 expiry_ms = 0;
    };

    bool is_written(const RowMarker& m);
    bool is_live(const RowMarker& m, S64 now_ms);

    // An element of a non-frozen collection or a field of a non-frozen user type, written and
    // deleted on its own.
    struct ElementCell {
        // What names the element: a set or map element's key, a list element's position, a field's
        // index. See the paths below.
        DynamicArray<U8> path;
        CellHeader       cell;
        ColumnValue      value; // Null for a set element, whose path is its value, and when not live
    };

    // The state of a multi-cell column (type::is_multi_cell).
    struct Elements {
        // Hides the elements written at or before it, as assigning the whole column does.
        Deletion                  deletion;
        DynamicArray<ElementCell> cells; // in the order of their paths, which are distinct
    };

    // @note keys that compare equal name one element, whatever their bytes: 1.0 and 1.00.
    // A list orders its elements by position. Appended ones come after every position this
    // process gave out before, prepended ones ahead of them
    DynamicArray<U8> key_path(const ColumnValue& key, const type::Type& key_type);
    DynamicArray<U8> field_path(U64 field);
    DynamicArray<U8> appended_path();
    DynamicArray<U8> prepended_path();

    // A row, or a partition's static row.
    struct Row {
        RowMarker marker;
        // The row's own deletion, apart from any partition or range deletion covering it.
        Deletion deletion;
        // One per table column: the live value, or Null for an unwritten slot, a tombstone or a cell
        // that had expired when the row was read.
        DynamicArray<ColumnValue> values;
        // One per table column.
        DynamicArray<CellHeader> cells;
        // One per table column, used by multi-cell ones. Their `values` and `cells` are derived from
        // it: the live elements, and a header that is live as long as any of them.
        DynamicArray<Elements> elements;
    };

    Row  empty_row(U64 column_count);
    bool has_value(const Row& row, U64 slot);

    // Sets a multi-cell slot, deriving its value and header.
    void set_elements(Row& row, U64 slot, Elements elements, const type::Type& type, S64 now_ms);

    // The elements of `value` as writes of their own, each with the header `cell`.
    Elements elements_of(const ColumnValue& value, const type::Type& type, const CellHeader& cell);

    // Merges `update` into `elements`, both of a column of `type`, by last-write-wins.
    void reconcile_elements(Elements& elements, Elements update, const type::Type& type, S64 now_ms);

    // Appends `elements` as a row stores them, behind their size in bytes.
    void append_elements(DynamicArray<U8>& out, const Elements& elements, const type::Type& type);
    // The stored elements `r` starts with, without their size.
    ByteReader take_elements(ByteReader& r);
    Elements   decode_elements(ByteReader stored, const type::Type& type);

    // The value and header that a column's elements amount to.
    struct Assembled {
        CellHeader  cell;
        ColumnValue value;
    };
    Assembled assemble_elements(const Elements& elements, const type::Type& type, S64 now_ms);
    // The same from their stored form, without building the elements.
    Assembled assemble_stored_elements(ByteReader stored, const type::Type& type, S64 now_ms);

    // Whether write `a` of a slot wins over write `b` under last-write-wins: the higher timestamp;
    // at equal timestamps a tombstone, then the later deletion, then the greater value, then the
    // later expiry. `type` is the slot's column type.
    bool cell_wins(const CellHeader& a, const ColumnValue& a_value, const CellHeader& b, const ColumnValue& b_value, const type::Type& type, S64 now_ms);

    // One per slot.
    using SlotTypes = TArrayView<const type::Type* const, U64>;

    // Reconciles `update` into `row` slot by slot, by last-write-wins.
    // @note a deleted counter stays deleted, whatever the timestamps, until its deletion is purged
    void reconcile_row(Row& row, Row update, SlotTypes types, S64 now_ms);

    // Drops what `outer` (a partition or range deletion) or the row's own deletion shadows, and
    // the row's deletion when `outer` already covers it.
    void drop_shadowed(Row& row, Deletion outer, SlotTypes types);

    // Drops the cells of `slot` written at or before `dropped_at_us`.
    void drop_cells_written_until(Row& row, U64 slot, S64 dropped_at_us);

    // Turns cells that expired by `now_ms` into tombstones, drops an expired marker, and drops
    // tombstones deleted before `gc_before_ms`. Derives the values of multi-cell slots again.
    void expire_and_purge(Row& row, SlotTypes types, S64 now_ms, S64 gc_before_ms);

    // Until when a row is live, judged by its marker and the cells in `liveness_slots`.
    struct Liveness {
        bool live = false;
        // Server time the row stops being live. 0: never, or not live.
        S64 expiry_ms = 0;
    };
    Liveness row_liveness(const Row& row, TArrayView<const U64, U64> liveness_slots, S64 now_ms);

    // Whether the row records a deletion that must outlive its live data.
    bool has_tombstones(const Row& row);

    // One end of a range of clustering keys.
    struct ClusteringBound {
        // false: the range is open on this end, and `inclusive` and `key` are unused.
        bool present   = false;
        bool inclusive = true;
        // An encoded clustering key or a prefix of one, which covers every key it starts.
        DynamicArray<U8> key;
    };

    struct RangeTombstone {
        ClusteringBound start;
        ClusteringBound end;
        Deletion        deletion;
    };

    // The deletions a partition keeps apart from its live rows.
    struct PartitionDeletions {
        // The deletion of the whole partition; unwritten when it was never deleted.
        Deletion                     partition;
        DynamicArray<RangeTombstone> ranges;
    };

    // Adds `rt` unless the partition deletion or an equal range with a later deletion covers it.
    // @profile ranges are not coalesced, so a partition's deletions grow with each range delete
    // until they are purged.
    void add_range_tombstone(PartitionDeletions& d, RangeTombstone rt);

    // Drops ranges the partition deletion shadows or that were deleted before `gc_before_ms`, and
    // a partition deletion deleted before it.
    void purge_deletions(PartitionDeletions& d, S64 gc_before_ms);

    bool deletes_nothing(const PartitionDeletions& d);
}

// shared by the module's implementation units
namespace cql::cells {
    // the type of the element's value; for a set, which stores none, its key's
    const type::Type& element_type(const type::Type& type, const DynamicArray<U8>& path);
    const type::Type& element_type(const type::Type& type, const U8* path);
    // orders values as their serialized bytes, which is how Cassandra breaks timestamp ties
    Ordering compare_values(const ColumnValue& a, const ColumnValue& b, const type::Type& type);
    // orders the paths of a column of `type`: keys by value, positions and fields by number
    Ordering compare_paths(const DynamicArray<U8>& a, const DynamicArray<U8>& b, const type::Type& type);
}
