export module cql.engine.storage.cells;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.language.column_value;
import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

// Last-write-wins state of rows and the rules that merge it. Every write and deletion carries a
// timestamp; merging two states keeps, part by part, the one with the higher timestamp, so merging
// is commutative, associative and idempotent, counters aside. Nothing here reads a clock: `now_ms`
// is an input.
export namespace cql::cells {
    constexpr S64 NO_TIMESTAMP = MIN_S64;

    // A deletion: `ts_us` orders it against writes, `local_ms` (server time when it was made)
    // decides when it may be purged.
    struct DeletionTime {
        S64 ts_us    = NO_TIMESTAMP;
        S64 local_ms = 0;
    };

    inline bool is_deletion(DeletionTime d) {
        return d.ts_us != NO_TIMESTAMP;
    }

    // Whether a write at `ts_us` is shadowed by `d`.
    inline bool shadows(DeletionTime d, S64 ts_us) {
        return ts_us <= d.ts_us;
    }

    DeletionTime later_deletion(DeletionTime a, DeletionTime b);

    enum CellFlags : U8 {
        CELL_TOMBSTONE = 0x01,
        // A live cell that becomes a tombstone at local_deletion_ms.
        CELL_EXPIRING = 0x02,
    };

    // A cell write without its value. A tombstone's local_deletion_ms is when it was deleted; an
    // expiring cell's is when it expires.
    struct CellInfo {
        S64 ts_us             = NO_TIMESTAMP;
        S64 local_deletion_ms = 0;
        U8  flags             = 0;
    };

    inline bool has_cell(const CellInfo& c) {
        return c.ts_us != NO_TIMESTAMP;
    }
    inline bool is_tombstone(const CellInfo& c) {
        return (c.flags & CELL_TOMBSTONE) != 0;
    }
    inline bool is_expiring(const CellInfo& c) {
        return (c.flags & CELL_EXPIRING) != 0;
    }
    inline bool is_live(const CellInfo& c, S64 now_ms) {
        return has_cell(c) && !is_tombstone(c) && (!is_expiring(c) || now_ms < c.local_deletion_ms);
    }

    CellInfo live_cell(S64 ts_us, S64 expiry_ms = 0);
    CellInfo tombstone_cell(S64 ts_us, S64 now_ms);

    // The primary-key liveness an INSERT writes: it keeps a row alive with no other live cell.
    struct Marker {
        S64 ts_us     = NO_TIMESTAMP;
        S64 expiry_ms = 0; // 0: never expires
    };

    inline bool has_marker(const Marker& m) {
        return m.ts_us != NO_TIMESTAMP;
    }
    inline bool is_live(const Marker& m, S64 now_ms) {
        return has_marker(m) && (m.expiry_ms == 0 || now_ms < m.expiry_ms);
    }

    // A row, or a partition's static row. `values` and `cells` have one slot per table column.
    // @note values[i] is a live value or Null: tombstones, and cells expired when the row was
    // read, hold Null.
    struct Row {
        Marker                    marker;
        DeletionTime              deletion;
        DynamicArray<ColumnValue> values;
        DynamicArray<CellInfo>    cells;
    };

    Row  empty_row(U64 column_count);
    bool has_value(const Row& row, U64 slot);

    // Whether write `a` of a slot wins over write `b` under last-write-wins: the higher timestamp;
    // at equal timestamps a tombstone, then the later deletion, then the greater value, then the
    // later expiry. `type` is the slot's column type.
    bool cell_wins_reconciliation(const CellInfo& a, const ColumnValue& a_value, const CellInfo& b, const ColumnValue& b_value, const type::Type& type, S64 now_ms);

    // Reconciles `update` into `row` slot by slot, by last-write-wins. `types` has one entry per slot.
    void reconcile_row(Row& row, Row update, TArrayView<const type::Type* const, U64> types, S64 now_ms);

    // Drops what `outer` (a partition or range deletion) or the row's own deletion shadows, and
    // the row's deletion when `outer` already covers it.
    void drop_shadowed(Row& row, DeletionTime outer);

    // Drops the cells of `slot` written at or before `dropped_at_us`.
    void drop_cells_until(Row& row, U64 slot, S64 dropped_at_us);

    // Turns cells that expired by `now_ms` into tombstones, drops an expired marker, and drops
    // tombstones deleted before `gc_before_ms`.
    void expire_and_purge(Row& row, S64 now_ms, S64 gc_before_ms);

    // Until when a row is live, judged by its marker and the cells in `liveness_slots`.
    struct Liveness {
        bool live       = false;
        S64  expires_ms = 0; // 0: never, while live
    };
    Liveness row_liveness(const Row& row, TArrayView<const U64, U64> liveness_slots, S64 now_ms);

    // Whether the row records a deletion that must outlive its live data.
    bool has_tombstones(const Row& row);

    // A range of clustering keys. An absent bound is open; a bound may be a clustering prefix,
    // which covers every key it starts.
    struct ClusteringBound {
        bool             present   = false;
        bool             inclusive = true;
        DynamicArray<U8> key;
    };

    struct RangeTombstone {
        ClusteringBound start;
        ClusteringBound end;
        DeletionTime    deletion;
    };

    // `compare` orders clustering keys, a prefix comparing equal to the keys it starts.
    template<typename Compare>
    bool range_covers(const RangeTombstone& rt, TArrayView<const U8, U16> ck, const Compare& compare) {
        auto view = [](const DynamicArray<U8>& k) {
            return TArrayView<const U8, U16>(k.ptr, static_cast<U16>(k.length));
        };
        if (rt.start.present) {
            Ordering o = compare(ck, view(rt.start.key));
            if (o == Ordering::Less || (o == Ordering::Equal && !rt.start.inclusive)) {
                return false;
            }
        }
        if (rt.end.present) {
            Ordering o = compare(ck, view(rt.end.key));
            if (o == Ordering::Greater || (o == Ordering::Equal && !rt.end.inclusive)) {
                return false;
            }
        }
        return true;
    }

    // The deletions a partition keeps apart from its live rows.
    struct PartitionDeletions {
        DeletionTime                 partition;
        DynamicArray<RangeTombstone> ranges;
    };

    // The deletion that covers clustering key `ck`: the partition's, or a later range's.
    template<typename Compare>
    DeletionTime covering_deletion(const PartitionDeletions& d, TArrayView<const U8, U16> ck, const Compare& compare) {
        DeletionTime out = d.partition;
        for (const RangeTombstone& rt : d.ranges) {
            if (rt.deletion.ts_us > out.ts_us && range_covers(rt, ck, compare)) {
                out = rt.deletion;
            }
        }
        return out;
    }

    // Adds `rt` unless the partition deletion or an equal range with a later deletion covers it.
    // @profile ranges are not coalesced, so a partition's deletions grow with each range delete
    // until they are purged.
    void add_range_tombstone(PartitionDeletions& d, RangeTombstone rt);

    // Drops ranges the partition deletion shadows or that were deleted before `gc_before_ms`, and
    // a partition deletion deleted before it.
    void purge_deletions(PartitionDeletions& d, S64 gc_before_ms);

    inline bool is_empty(const PartitionDeletions& d) {
        return !is_deletion(d.partition) && d.ranges.length == 0;
    }
}
