export module cql.engine.storage.cells;

import plexdb.base;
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
        // A live cell whose value is Empty, which stores no value bytes.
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
    // Whether value bytes follow the cell's header in a stored row.
    bool has_stored_value(const CellHeader& c);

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
    };

    Row  empty_row(U64 column_count);
    bool has_value(const Row& row, U64 slot);

    // Whether write `a` of a slot wins over write `b` under last-write-wins: the higher timestamp;
    // at equal timestamps a tombstone, then the later deletion, then the greater value, then the
    // later expiry. `type` is the slot's column type.
    bool cell_wins(const CellHeader& a, const ColumnValue& a_value, const CellHeader& b, const ColumnValue& b_value, const type::Type& type, S64 now_ms);

    // Reconciles `update` into `row` slot by slot, by last-write-wins. `types` has one entry per slot.
    void reconcile_row(Row& row, Row update, TArrayView<const type::Type* const, U64> types, S64 now_ms);

    // Drops what `outer` (a partition or range deletion) or the row's own deletion shadows, and
    // the row's deletion when `outer` already covers it.
    void drop_shadowed(Row& row, Deletion outer);

    // Drops the cells of `slot` written at or before `dropped_at_us`.
    void drop_cells_written_until(Row& row, U64 slot, S64 dropped_at_us);

    // Turns cells that expired by `now_ms` into tombstones, drops an expired marker, and drops
    // tombstones deleted before `gc_before_ms`.
    void expire_and_purge(Row& row, S64 now_ms, S64 gc_before_ms);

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
