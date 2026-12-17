module cql.engine.storage.cells;

import plexdb.os;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.language.codec;

namespace cql::cells {
    bool is_written(Deletion d) {
        return d.ts_us != NO_TIMESTAMP;
    }

    bool deletion_shadows(Deletion d, S64 ts_us) {
        return ts_us <= d.ts_us;
    }

    bool is_written(const CellHeader& c) {
        return c.ts_us != NO_TIMESTAMP;
    }

    bool is_tombstone(const CellHeader& c) {
        return (c.flags & CELL_TOMBSTONE) != 0;
    }

    bool has_stored_value(const CellHeader& c) {
        return (c.flags & (CELL_TOMBSTONE | CELL_EMPTY)) == 0;
    }

    bool is_expiring(const CellHeader& c) {
        return (c.flags & CELL_EXPIRING) != 0;
    }

    bool is_live(const CellHeader& c, S64 now_ms) {
        return is_written(c) && !is_tombstone(c) && (!is_expiring(c) || now_ms < c.dead_from_ms);
    }

    bool is_written(const RowMarker& m) {
        return m.ts_us != NO_TIMESTAMP;
    }

    bool is_live(const RowMarker& m, S64 now_ms) {
        return is_written(m) && (m.expiry_ms == 0 || now_ms < m.expiry_ms);
    }

    bool deletes_nothing(const PartitionDeletions& d) {
        return !is_written(d.partition) && d.ranges.length == 0;
    }

    Deletion later_deletion(Deletion a, Deletion b) {
        if (a.ts_us != b.ts_us) {
            return a.ts_us > b.ts_us ? a : b;
        }
        return a.deleted_at_ms >= b.deleted_at_ms ? a : b;
    }

    CellHeader live_cell(S64 ts_us, S64 expiry_ms) {
        return CellHeader{.ts_us = ts_us, .dead_from_ms = expiry_ms, .flags = U8(expiry_ms != 0 ? CELL_EXPIRING : 0)};
    }

    CellHeader tombstone_cell(S64 ts_us, S64 now_ms) {
        return CellHeader{.ts_us = ts_us, .dead_from_ms = now_ms, .flags = CELL_TOMBSTONE};
    }

    Row empty_row(U64 column_count) {
        Row row;
        resize(row.values, column_count);
        resize(row.cells, column_count);
        for (ColumnValue& v : row.values) {
            v = ColumnValue{Null{}};
        }
        return row;
    }

    bool has_value(const Row& row, U64 slot) {
        return slot < row.values.length && !type_matches_tag<Null>(row.values[slot]);
    }

    // Orders values as their serialized bytes, which is how Cassandra breaks timestamp ties.
    static Ordering compare_values(const ColumnValue& a, const ColumnValue& b, const type::Type& type) {
        bool a_null = type_matches_tag<Null>(a);
        bool b_null = type_matches_tag<Null>(b);
        if (a_null || b_null) {
            return a_null == b_null ? Ordering::Equal : a_null ? Ordering::Less
                                                               : Ordering::Greater;
        }
        DynamicArray<U8> ab, bb;
        codec::append_stored(ab, a, type);
        codec::append_stored(bb, b, type);
        int c = os::memory_compare(ab.ptr, bb.ptr, min(ab.length, bb.length));
        if (c != 0) {
            return c < 0 ? Ordering::Less : Ordering::Greater;
        }
        return ab.length == bb.length ? Ordering::Equal : ab.length < bb.length ? Ordering::Less
                                                                                : Ordering::Greater;
    }

    // A live cell that never expires outlasts every expiring one.
    static S64 expiry_rank(const CellHeader& c) {
        return is_expiring(c) ? c.dead_from_ms : MAX_S64;
    }

    bool cell_wins(const CellHeader& a, const ColumnValue& a_value, const CellHeader& b, const ColumnValue& b_value, const type::Type& type, S64 now_ms) {
        if (a.ts_us != b.ts_us) {
            return a.ts_us > b.ts_us;
        }
        bool a_live = is_live(a, now_ms);
        bool b_live = is_live(b, now_ms);
        if (a_live != b_live) {
            return !a_live;
        }
        if (!a_live && a.dead_from_ms != b.dead_from_ms) {
            return a.dead_from_ms > b.dead_from_ms;
        }
        if (!a_live && a.flags != b.flags) {
            return is_tombstone(a);
        }
        Ordering order = compare_values(a_value, b_value, type);
        if (order != Ordering::Equal) {
            return order == Ordering::Greater;
        }
        return expiry_rank(a) > expiry_rank(b);
    }

    static S64 marker_rank(const RowMarker& m) {
        return m.expiry_ms != 0 ? m.expiry_ms : MAX_S64;
    }

    static bool is_counter(const type::Type& type) {
        return type_matches_tag<type::Basic>(type.value) && get<type::Basic>(type.value) == type::Basic::counter;
    }

    void reconcile_row(Row& row, Row update, TArrayView<const type::Type* const, U64> types, S64 now_ms) {
        if (update.marker.ts_us > row.marker.ts_us || (update.marker.ts_us == row.marker.ts_us && marker_rank(update.marker) > marker_rank(row.marker))) {
            row.marker = update.marker;
        }
        row.deletion = later_deletion(row.deletion, update.deletion);
        for (U64 i = 0; i < update.cells.length && i < row.cells.length; i++) {
            // @note a counter update already holds the sum it read, so it replaces the stored
            // cell rather than reconciling with it
            bool counter_update = is_counter(*types[i]) && is_live(update.cells[i], now_ms);
            if (is_written(update.cells[i]) && (counter_update || cell_wins(update.cells[i], update.values[i], row.cells[i], row.values[i], *types[i], now_ms))) {
                row.cells[i]  = update.cells[i];
                row.values[i] = move(update.values[i]);
            }
        }
        drop_shadowed(row, Deletion{});
    }

    static void clear_slot(Row& row, U64 slot) {
        row.cells[slot]  = CellHeader{};
        row.values[slot] = ColumnValue{Null{}};
    }

    void drop_shadowed(Row& row, Deletion outer) {
        Deletion effective = later_deletion(outer, row.deletion);
        if (row.deletion.ts_us <= outer.ts_us) {
            row.deletion = Deletion{};
        }
        if (!is_written(effective)) {
            return;
        }
        if (deletion_shadows(effective, row.marker.ts_us)) {
            row.marker = RowMarker{};
        }
        for (U64 i = 0; i < row.cells.length; i++) {
            if (is_written(row.cells[i]) && deletion_shadows(effective, row.cells[i].ts_us)) {
                clear_slot(row, i);
            }
        }
    }

    void drop_cells_written_until(Row& row, U64 slot, S64 dropped_at_us) {
        if (slot < row.cells.length && is_written(row.cells[slot]) && row.cells[slot].ts_us <= dropped_at_us) {
            clear_slot(row, slot);
        }
    }

    void expire_and_purge(Row& row, S64 now_ms, S64 gc_before_ms) {
        if (is_written(row.marker) && !is_live(row.marker, now_ms)) {
            row.marker = RowMarker{};
        }
        for (U64 i = 0; i < row.cells.length; i++) {
            CellHeader& c = row.cells[i];
            if (is_expiring(c) && now_ms >= c.dead_from_ms) {
                c.flags       = CELL_TOMBSTONE;
                row.values[i] = ColumnValue{Null{}};
            }
            if (is_tombstone(c) && c.dead_from_ms < gc_before_ms) {
                clear_slot(row, i);
            }
        }
        if (is_written(row.deletion) && row.deletion.deleted_at_ms < gc_before_ms) {
            row.deletion = Deletion{};
        }
    }

    Liveness row_liveness(const Row& row, TArrayView<const U64, U64> liveness_slots, S64 now_ms) {
        bool live    = is_live(row.marker, now_ms);
        bool forever = live && row.marker.expiry_ms == 0;
        S64  expires = live ? row.marker.expiry_ms : 0;
        for (U64 slot : liveness_slots) {
            const CellHeader& c = row.cells[slot];
            if (!is_live(c, now_ms)) {
                continue;
            }
            live    = true;
            forever = forever || !is_expiring(c);
            expires = is_expiring(c) ? max(expires, c.dead_from_ms) : expires;
        }
        return Liveness{.live = live, .expiry_ms = forever ? 0 : expires};
    }

    bool has_tombstones(const Row& row) {
        bool any = is_written(row.deletion);
        for (const CellHeader& c : row.cells) {
            any = any || is_tombstone(c);
        }
        return any;
    }

    static bool same_bound(const ClusteringBound& a, const ClusteringBound& b) {
        return a.present == b.present && (!a.present || (a.inclusive == b.inclusive && a.key.length == b.key.length && os::memory_compare(a.key.ptr, b.key.ptr, a.key.length) == 0));
    }

    void add_range_tombstone(PartitionDeletions& d, RangeTombstone rt) {
        if (deletion_shadows(d.partition, rt.deletion.ts_us)) {
            return;
        }
        for (RangeTombstone& existing : d.ranges) {
            if (same_bound(existing.start, rt.start) && same_bound(existing.end, rt.end)) {
                existing.deletion = later_deletion(existing.deletion, rt.deletion);
                return;
            }
        }
        push_back(d.ranges, move(rt));
    }

    void purge_deletions(PartitionDeletions& d, S64 gc_before_ms) {
        if (is_written(d.partition) && d.partition.deleted_at_ms < gc_before_ms) {
            d.partition = Deletion{};
        }
        DynamicArray<RangeTombstone> kept;
        for (RangeTombstone& rt : d.ranges) {
            if (!deletion_shadows(d.partition, rt.deletion.ts_us) && rt.deletion.deleted_at_ms >= gc_before_ms) {
                push_back(kept, move(rt));
            }
        }
        d.ranges = move(kept);
    }
}
