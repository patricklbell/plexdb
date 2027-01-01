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

    void put_deletion(DynamicArray<U8>& out, const Deletion& d) {
        put(out, d.ts_us);
        put(out, d.deleted_at_ms);
    }

    Deletion take_deletion(ByteReader& r) {
        Deletion d;
        d.ts_us         = take<S64>(r);
        d.deleted_at_ms = take<S64>(r);
        return d;
    }

    // @note a cell that is neither a tombstone nor expiring stores no deletion time
    void put_cell_header(DynamicArray<U8>& out, const CellHeader& c) {
        put(out, c.flags);
        put(out, c.ts_us);
        if (c.flags != 0) {
            put(out, c.dead_from_ms);
        }
    }

    CellHeader take_cell_header(ByteReader& r) {
        CellHeader c;
        c.flags = take<U8>(r);
        c.ts_us = take<S64>(r);
        if (c.flags != 0) {
            c.dead_from_ms = take<S64>(r);
        }
        return c;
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
        resize(row.elements, column_count);
        for (ColumnValue& v : row.values) {
            v = ColumnValue{Null{}};
        }
        return row;
    }

    bool has_value(const Row& row, U64 slot) {
        return slot < row.values.length && !type_matches_tag<Null>(row.values[slot]);
    }

    static Ordering ordering_of(S64 difference) {
        if (difference == 0) {
            return Ordering::Equal;
        }
        return difference < 0 ? Ordering::Less : Ordering::Greater;
    }

    static Ordering compare_bytes(const DynamicArray<U8>& a, const DynamicArray<U8>& b) {
        S32 order = os::memory_compare(a.ptr, b.ptr, min(a.length, b.length));
        return ordering_of(order != 0 ? S64(order) : S64(a.length) - S64(b.length));
    }

    Ordering compare_values(const ColumnValue& a, const ColumnValue& b, const type::Type& type) {
        bool a_null = type_matches_tag<Null>(a);
        bool b_null = type_matches_tag<Null>(b);
        if (a_null || b_null) {
            return ordering_of(S32(b_null) - S32(a_null));
        }
        DynamicArray<U8> a_bytes;
        DynamicArray<U8> b_bytes;
        codec::append_body(a_bytes, a, type);
        codec::append_body(b_bytes, b, type);
        return compare_bytes(a_bytes, b_bytes);
    }

    static void derive_multi_cell_slots(Row& row, SlotTypes types, S64 now_ms) {
        for (U64 i = 0; i < row.elements.length; i++) {
            if (type::is_multi_cell(*types[i])) {
                Assembled assembled = assemble_elements(row.elements[i], *types[i], now_ms);
                row.cells[i]        = assembled.cell;
                row.values[i]       = move(assembled.value);
            }
        }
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

    // whether `update` replaces `stored`, two writes of one counter
    // @note a live update holds the sum it read, so it replaces the stored one rather than
    // reconciling with it
    static bool counter_update_wins(const CellHeader& update, const CellHeader& stored) {
        return is_tombstone(update) ? !is_tombstone(stored) || update.ts_us > stored.ts_us : !is_tombstone(stored);
    }

    void reconcile_row(Row& row, Row update, SlotTypes types, S64 now_ms) {
        if (update.marker.ts_us > row.marker.ts_us || (update.marker.ts_us == row.marker.ts_us && marker_rank(update.marker) > marker_rank(row.marker))) {
            row.marker = update.marker;
        }
        row.deletion = later_deletion(row.deletion, update.deletion);
        for (U64 i = 0; i < update.cells.length && i < row.cells.length; i++) {
            if (type::is_multi_cell(*types[i])) {
                reconcile_elements(row.elements[i], move(update.elements[i]), *types[i], now_ms);
                continue;
            }
            if (!is_written(update.cells[i])) {
                continue;
            }
            bool wins = type::is_counter(*types[i])
                          ? counter_update_wins(update.cells[i], row.cells[i])
                          : cell_wins(update.cells[i], update.values[i], row.cells[i], row.values[i], *types[i], now_ms);
            if (wins) {
                row.cells[i]  = update.cells[i];
                row.values[i] = move(update.values[i]);
            }
        }
        drop_shadowed(row, Deletion{}, types);
        derive_multi_cell_slots(row, types, now_ms);
    }

    static void clear_slot(Row& row, U64 slot) {
        row.cells[slot]  = CellHeader{};
        row.values[slot] = ColumnValue{Null{}};
    }

    template<typename Keep>
    static void keep_elements(Elements& elements, const Keep& keep) {
        U64 kept = 0;
        for (U64 i = 0; i < elements.cells.length; i++) {
            if (keep(elements.cells[i])) {
                if (kept != i) {
                    elements.cells[kept] = move(elements.cells[i]);
                }
                kept++;
            }
        }
        resize(elements.cells, kept);
    }

    // drops the elements and the elements' deletion written at or before `ts_us`
    static void drop_elements_written_until(Elements& elements, S64 ts_us) {
        if (elements.deletion.ts_us <= ts_us) {
            elements.deletion = Deletion{};
        }
        keep_elements(elements, [ts_us](const ElementCell& e) { return e.cell.ts_us > ts_us; });
    }

    Ordering compare_paths(const DynamicArray<U8>& a, const DynamicArray<U8>& b, const type::Type& type) {
        const Ordering bytes = compare_bytes(a, b);
        const bool     keyed = type_matches_tag<type::Set>(type.value) || type_matches_tag<type::Map>(type.value);
        if (!keyed || bytes == Ordering::Equal) {
            return bytes;
        }
        const type::Type& key = *type::contained_type(type, type_matches_tag<type::Map>(type.value));
        return ordering_of(compare_typed_values(codec::decode_body(a.ptr, a.length, key), codec::decode_body(b.ptr, b.length, key), key));
    }

    void reconcile_elements(Elements& elements, Elements update, const type::Type& type, S64 now_ms) {
        elements.deletion = later_deletion(elements.deletion, update.deletion);
        DynamicArray<ElementCell> merged;
        reserve(merged, elements.cells.length + update.cells.length);
        U64 a = 0;
        U64 b = 0;
        while (a < elements.cells.length || b < update.cells.length) {
            Ordering order = Ordering::Less;
            if (a == elements.cells.length) {
                order = Ordering::Greater;
            } else if (b < update.cells.length) {
                order = compare_paths(elements.cells[a].path, update.cells[b].path, type);
            }
            if (order == Ordering::Less) {
                push_back(merged, move(elements.cells[a++]));
            } else if (order == Ordering::Greater) {
                push_back(merged, move(update.cells[b++]));
            } else {
                ElementCell&      stored  = elements.cells[a++];
                ElementCell&      written = update.cells[b++];
                const type::Type& value   = element_type(type, stored.path);
                bool              wins    = cell_wins(written.cell, written.value, stored.cell, stored.value, value, now_ms);
                push_back(merged, move(wins ? written : stored));
            }
        }
        elements.cells = move(merged);
        if (is_written(elements.deletion)) {
            keep_elements(elements, [&](const ElementCell& e) { return !deletion_shadows(elements.deletion, e.cell.ts_us); });
        }
    }

    void drop_shadowed(Row& row, Deletion outer, SlotTypes types) {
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
            if (type::is_multi_cell(*types[i])) {
                drop_elements_written_until(row.elements[i], effective.ts_us);
                continue;
            }
            // @note a counter's sum holds updates from before the deletion, whatever its timestamp
            bool stale_counter = type::is_counter(*types[i]) && !is_tombstone(row.cells[i]);
            if (is_written(row.cells[i]) && (stale_counter || deletion_shadows(effective, row.cells[i].ts_us))) {
                clear_slot(row, i);
            }
        }
    }

    void drop_cells_written_until(Row& row, U64 slot, S64 dropped_at_us) {
        if (slot < row.elements.length) {
            drop_elements_written_until(row.elements[slot], dropped_at_us);
        }
        if (slot < row.cells.length && is_written(row.cells[slot]) && row.cells[slot].ts_us <= dropped_at_us) {
            clear_slot(row, slot);
        }
    }

    // expires the cell and its value; false once it may be forgotten
    static bool expire_cell(CellHeader& cell, ColumnValue& value, S64 now_ms, S64 gc_before_ms) {
        if (is_expiring(cell) && now_ms >= cell.dead_from_ms) {
            cell.flags = CELL_TOMBSTONE;
            value      = ColumnValue{Null{}};
        }
        return !is_tombstone(cell) || cell.dead_from_ms >= gc_before_ms;
    }

    void expire_and_purge(Row& row, SlotTypes types, S64 now_ms, S64 gc_before_ms) {
        if (is_written(row.marker) && !is_live(row.marker, now_ms)) {
            row.marker = RowMarker{};
        }
        for (U64 i = 0; i < row.cells.length; i++) {
            if (type::is_multi_cell(*types[i])) {
                Elements& elements = row.elements[i];
                keep_elements(elements, [&](ElementCell& e) { return expire_cell(e.cell, e.value, now_ms, gc_before_ms); });
                if (elements.deletion.deleted_at_ms < gc_before_ms) {
                    elements.deletion = Deletion{};
                }
            } else if (!expire_cell(row.cells[i], row.values[i], now_ms, gc_before_ms)) {
                clear_slot(row, i);
            }
        }
        if (is_written(row.deletion) && row.deletion.deleted_at_ms < gc_before_ms) {
            row.deletion = Deletion{};
        }
        derive_multi_cell_slots(row, types, now_ms);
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
        for (const Elements& elements : row.elements) {
            any = any || is_written(elements.deletion);
            for (const ElementCell& e : elements.cells) {
                any = any || is_tombstone(e.cell);
            }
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
