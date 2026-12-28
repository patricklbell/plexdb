module;
#include <coroutine>

module cql.engine.storage.partition;

import plexdb.btree;
import plexdb.btree.types;
import plexdb.os;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.language.codec;
import cql.language.types;
import cql.engine.storage.indexes;
import cql.engine.storage.io;
import cql.engine.storage.key;
import cql.engine.storage.rows;

namespace cql::engine {
    static KeyView key_view(const DynamicArray<U8>& bytes) {
        return KeyView(bytes.ptr, static_cast<U16>(bytes.length));
    }

    static DynamicArray<U8> copy_key(KeyView key) {
        DynamicArray<U8> out;
        resize(out, U64(key.length));
        os::memory_copy(out.ptr, key.ptr, key.length);
        return out;
    }

    static bool same_key(KeyView a, const DynamicArray<U8>& b) {
        return a.length == b.length && os::memory_compare(a.ptr, b.ptr, a.length) == 0;
    }

    // ========================================================================
    // stored deletions
    //   A partition's record in the deletions tree:
    //     U8 flags (PARTITION_DELETED, HAS_STATIC), [partition deletion: S64 ts, S64 local]
    //     U32 range count, per range: start bound, end bound, S64 ts, S64 local
    //       a bound: U8 (1 present, 2 inclusive), U16 key length, key
    //     [static row: header, column mask, cells]
    //     U32 row count, per row: U16 key length, key, header, column mask, cells
    // ========================================================================
    struct DeadRow {
        DynamicArray<U8> ck;
        cells::Row       row;
    };

    struct StoredDeletions {
        cells::PartitionDeletions deletions;
        Optional<cells::Row>      static_row;
        DynamicArray<DeadRow>     rows;
    };

    constexpr U8 RECORD_PARTITION_DELETED = 0x01;
    constexpr U8 RECORD_HAS_STATIC        = 0x02;

    static bool is_empty(const StoredDeletions& d) {
        return cells::deletes_nothing(d.deletions) && !d.static_row && d.rows.length == 0;
    }

    template<typename T>
    static void put(DynamicArray<U8>& out, const T& v) {
        const U8* p = reinterpret_cast<const U8*>(&v);
        for (U64 i = 0; i < sizeof(T); i++) {
            push_back(out, p[i]);
        }
    }

    static void put_key(DynamicArray<U8>& out, const DynamicArray<U8>& key) {
        put(out, static_cast<U16>(key.length));
        for (U8 b : key) {
            push_back(out, b);
        }
    }

    static void put_bound(DynamicArray<U8>& out, const cells::ClusteringBound& b) {
        put(out, static_cast<U8>((b.present ? 1 : 0) | (b.inclusive ? 2 : 0)));
        put_key(out, b.key);
    }

    static DynamicArray<U8> encode_deletions_record(const schema::Table* tbl, const StoredDeletions& d) {
        DynamicArray<U8> out;
        U8               flags = 0;
        flags |= cells::is_written(d.deletions.partition) ? RECORD_PARTITION_DELETED : 0;
        flags |= d.static_row ? RECORD_HAS_STATIC : 0;
        put(out, flags);
        if (cells::is_written(d.deletions.partition)) {
            put(out, d.deletions.partition.ts_us);
            put(out, d.deletions.partition.deleted_at_ms);
        }
        put(out, static_cast<U32>(d.deletions.ranges.length));
        for (const cells::RangeTombstone& rt : d.deletions.ranges) {
            put_bound(out, rt.start);
            put_bound(out, rt.end);
            put(out, rt.deletion.ts_us);
            put(out, rt.deletion.deleted_at_ms);
        }
        if (d.static_row) {
            write_row_cells(out, tbl, *d.static_row, io::RowHeader{}, is_static_slot);
        }
        put(out, static_cast<U32>(d.rows.length));
        for (const DeadRow& r : d.rows) {
            put_key(out, r.ck);
            write_row_cells(out, tbl, r.row, io::make_row_header(r.row, cells::Liveness{}), is_regular_slot);
        }
        return out;
    }

    template<typename T>
    static T take(const U8*& p) {
        T v = os::memory_cast<T>(p);
        p += sizeof(T);
        return v;
    }

    static DynamicArray<U8> take_key(const U8*& p) {
        U16              length = take<U16>(p);
        DynamicArray<U8> key    = copy_key(KeyView(p, length));
        p += length;
        return key;
    }

    static cells::ClusteringBound take_bound(const U8*& p) {
        U8 bits = take<U8>(p);
        return {.present = (bits & 1) != 0, .inclusive = (bits & 2) != 0, .key = take_key(p)};
    }

    static cells::Row take_row(const U8*& p, const schema::Table* tbl, S64 now_ms) {
        cells::Row row = cells::empty_row(tbl->cols.length);
        take_row_cells(p, tbl, now_ms, row, true);
        return row;
    }

    static StoredDeletions decode_deletions_record(const schema::Table* tbl, const U8* p, S64 now_ms) {
        StoredDeletions d;
        U8              flags = take<U8>(p);
        if ((flags & RECORD_PARTITION_DELETED) != 0) {
            d.deletions.partition.ts_us         = take<S64>(p);
            d.deletions.partition.deleted_at_ms = take<S64>(p);
        }
        U32 range_count = take<U32>(p);
        for (U32 i = 0; i < range_count; i++) {
            cells::RangeTombstone rt;
            rt.start                  = take_bound(p);
            rt.end                    = take_bound(p);
            rt.deletion.ts_us         = take<S64>(p);
            rt.deletion.deleted_at_ms = take<S64>(p);
            push_back(d.deletions.ranges, move(rt));
        }
        if ((flags & RECORD_HAS_STATIC) != 0) {
            d.static_row = take_row(p, tbl, now_ms);
        }
        U32 row_count = take<U32>(p);
        for (U32 i = 0; i < row_count; i++) {
            DeadRow r;
            r.ck  = take_key(p);
            r.row = take_row(p, tbl, now_ms);
            push_back(d.rows, move(r));
        }
        return d;
    }

    // ========================================================================
    // partition state
    // ========================================================================
    struct PartitionState {
        schema::Table*                  tbl;
        pager::WriteHandle              tx;
        S64                             now_ms;
        S64                             gc_before_ms;
        DynamicArray<U8>                pk;
        DynamicArray<U64>               live_slots;
        DynamicArray<const type::Type*> types; // one per slot
        // the partition's clustering tree; absent while a partition of a table with clustering keys
        // is not stored, and always in a table without
        Optional<U64>   clustering_page = {};
        StoredDeletions deleted         = {};
        bool            deleted_dirty   = false;
        bool            row_removed     = false;
    };

    static cells::SlotTypes slot_types(const PartitionState& p) {
        return cells::SlotTypes(p.types.ptr, p.types.length);
    }

    static Ordering compare_ck(const schema::Table* tbl, KeyView a, KeyView b) {
        return key::compare_clustering(*tbl, a, b);
    }

    static bool range_covers(const schema::Table* tbl, const cells::RangeTombstone& rt, KeyView ck) {
        if (rt.start.present) {
            Ordering o = compare_ck(tbl, ck, key_view(rt.start.key));
            if (o == Ordering::Less || (o == Ordering::Equal && !rt.start.inclusive)) {
                return false;
            }
        }
        if (rt.end.present) {
            Ordering o = compare_ck(tbl, ck, key_view(rt.end.key));
            if (o == Ordering::Greater || (o == Ordering::Equal && !rt.end.inclusive)) {
                return false;
            }
        }
        return true;
    }

    // The deletion that covers `ck`: the partition's, or a later range's.
    static cells::Deletion covering_deletion(const PartitionState& p, KeyView ck) {
        cells::Deletion out = p.deleted.deletions.partition;
        for (const cells::RangeTombstone& rt : p.deleted.deletions.ranges) {
            if (rt.deletion.ts_us > out.ts_us && range_covers(p.tbl, rt, ck)) {
                out = rt.deletion;
            }
        }
        return out;
    }

    static schema::RecordBTree<pager::WriteHandle> clustering_tree(const PartitionState& p) {
        return schema::clustering_btree(*p.tbl, p.tx, *p.clustering_page);
    }

    // Removes what the table's dropped columns shadow and what `outer` shadows, expires cells past
    // their TTL, and purges tombstones past gc_grace_seconds.
    static void purge_row(const PartitionState& p, cells::Row& row, cells::Deletion outer) {
        cells::drop_shadowed(row, outer, slot_types(p));
        for (U64 ci = 0; ci < p.tbl->cols.length; ci++) {
            if (p.tbl->cols[ci].dropped_at_us != MIN_S64) {
                cells::drop_cells_written_until(row, ci, p.tbl->cols[ci].dropped_at_us);
            }
        }
        cells::expire_and_purge(row, slot_types(p), p.now_ms, p.gc_before_ms);
    }

    // What indexes see of a stored row: its keys and the live values of the slots `keep` accepts.
    // @note a static row is indexed without its keys, under no clustering key
    static DynamicArray<ColumnValue> indexed_values(const PartitionState& p, KeyView pk, KeyView ck, const cells::Row& row, bool (*keep)(const schema::Table*, U64)) {
        if (p.tbl->indexes.length == 0) {
            return {};
        }
        DynamicArray<ColumnValue> values = cells::empty_row(p.tbl->cols.length).values;
        for (U64 ci = 0; ci < p.tbl->cols.length; ci++) {
            if (keep(p.tbl, ci) && cells::is_live(row.cells[ci], p.now_ms)) {
                values[ci] = row.values[ci];
            }
        }
        key::fill_key_slots(*p.tbl, pk, ck, values);
        return values;
    }

    static coroutine::Task<void> load_partition(PartitionState& p) {
        if (schema::has_clustering_keys(*p.tbl)) {
            auto         partitions = schema::partition_btree(*p.tbl, p.tx);
            StoredRecord partition  = co_await find_record(partitions, key_view(p.pk));
            if (partition.length > 0) {
                p.clustering_page = co_await clustering_page(p.tx, partition);
            }
        }
        if (p.tbl->deletions_page == 0) {
            co_return;
        }
        auto         deletions = schema::deletions_btree(*p.tbl, p.tx);
        StoredRecord record    = co_await find_record(deletions, key_view(p.pk));
        if (record.length > 0) {
            DynamicArray<U8> buffer;
            p.deleted = decode_deletions_record(p.tbl, (co_await load_record(p.tx, record, buffer)).ptr, p.now_ms);
        }
    }

    static coroutine::Task<void> store_partition(PartitionState& p, const cells::Row& static_row) {
        auto partitions = schema::partition_btree(*p.tbl, p.tx);
        co_await put_record(partitions, key_view(p.pk), encode_partition(p.tbl, *p.clustering_page, static_row));
    }

    static coroutine::Task<void> create_partition(PartitionState& p) {
        p.clustering_page = co_await schema::create_btree(p.tx);
        co_await store_partition(p, cells::empty_row(p.tbl->cols.length));
    }

    static Optional<U64> find_dead_row(const PartitionState& p, KeyView ck) {
        for (U64 i = 0; i < p.deleted.rows.length; i++) {
            if (same_key(ck, p.deleted.rows[i].ck)) {
                return i;
            }
        }
        return {};
    }

    static void remove_dead_row(PartitionState& p, U64 i) {
        p.deleted.rows[i] = move(p.deleted.rows[p.deleted.rows.length - 1]);
        pop_back(p.deleted.rows);
        p.deleted_dirty = true;
    }

    // Reconciles `update` with the row at `ck` (or only purges it when empty), then stores it with the
    // live rows, with the partition's deletions, or nowhere.
    static coroutine::Task<void> reconcile_and_store_row(PartitionState& p, KeyView ck, Optional<cells::Row> update) {
        schema::Table* tbl     = p.tbl;
        bool           ck_less = !schema::has_clustering_keys(*tbl);
        // @note a table without clustering keys keeps its rows in the partition tree
        KeyView key  = ck_less ? key_view(p.pk) : ck;
        auto    tree = [&] {
            return ck_less ? schema::partition_btree(*tbl, p.tx) : clustering_tree(p);
        };
        bool stored = false;

        cells::Row row = cells::empty_row(tbl->cols.length);
        if (ck_less || p.clustering_page) {
            auto         rows   = tree();
            StoredRecord record = co_await find_record(rows, key);
            stored              = record.length > 0;
            co_await read_row(p.tx, tbl, {.row = record}, p.now_ms, row, true);
        }
        DynamicArray<ColumnValue> old_values;
        if (stored) {
            old_values = indexed_values(p, key_view(p.pk), ck, row, is_regular_slot);
        }

        if (Optional<U64> dead = find_dead_row(p, ck)) {
            cells::reconcile_row(row, move(p.deleted.rows[*dead].row), slot_types(p), p.now_ms);
            remove_dead_row(p, *dead);
        }
        if (update) {
            cells::reconcile_row(row, move(*update), slot_types(p), p.now_ms);
        }
        purge_row(p, row, ck_less ? p.deleted.deletions.partition : covering_deletion(p, ck));
        cells::Liveness alive = cells::row_liveness(row, TArrayView<const U64, U64>(p.live_slots.ptr, p.live_slots.length), p.now_ms);

        if (alive.live) {
            if (!ck_less && !p.clustering_page) {
                co_await create_partition(p);
            }
            auto rows = tree();
            co_await put_record(rows, key, encode_row(tbl, row, io::make_row_header(row, alive)));
            co_await update_indexes(p.tx, tbl, key_view(p.pk), ck, old_values, indexed_values(p, key_view(p.pk), ck, row, is_regular_slot));
            co_return;
        }
        if (stored) {
            p.row_removed = true;
            auto rows     = tree();
            co_await remove_record(rows, key);
            co_await update_indexes(p.tx, tbl, key_view(p.pk), ck, old_values, {});
        }
        if (cells::has_tombstones(row)) {
            push_back(p.deleted.rows, DeadRow{.ck = copy_key(ck), .row = move(row)});
            p.deleted_dirty = true;
        }
    }

    static bool static_is_live(const PartitionState& p, const cells::Row& row) {
        for (U64 si : p.tbl->static_col_indices) {
            if (cells::is_live(row.cells[si], p.now_ms)) {
                return true;
            }
        }
        return false;
    }

    // Reconciles `update` with the static row (or only purges it), then decides whether the partition
    // still has anything live.
    static coroutine::Task<void> reconcile_and_store_static(PartitionState& p, Optional<cells::Row> update) {
        schema::Table* tbl        = p.tbl;
        auto           partitions = schema::partition_btree(*tbl, p.tx);
        cells::Row     row        = cells::empty_row(tbl->cols.length);
        if (p.clustering_page) {
            co_await read_row(p.tx, tbl, {.partition = co_await find_record(partitions, key_view(p.pk))}, p.now_ms, row, true);
        }
        DynamicArray<ColumnValue> old_values = indexed_values(p, KeyView{}, KeyView{}, row, is_static_slot);
        if (p.deleted.static_row) {
            cells::reconcile_row(row, move(*p.deleted.static_row), slot_types(p), p.now_ms);
            p.deleted.static_row = {};
            p.deleted_dirty      = true;
        }
        if (update) {
            cells::reconcile_row(row, move(*update), slot_types(p), p.now_ms);
        }
        purge_row(p, row, p.deleted.deletions.partition);
        row.deletion = {};
        row.marker   = {};

        bool live = static_is_live(p, row);
        if (live && !p.clustering_page) {
            co_await create_partition(p);
        }
        bool has_rows = false;
        if (p.clustering_page) {
            auto rows = clustering_tree(p);
            has_rows  = co_await btree::size(rows) > 0;
        }
        if (live || has_rows) {
            co_await store_partition(p, row);
        } else if (p.clustering_page) {
            co_await remove_record(partitions, key_view(p.pk));
            p.clustering_page = {};
        }
        if (!live && !has_rows && cells::has_tombstones(row)) {
            p.deleted.static_row = row;
            p.deleted_dirty      = true;
        }
        co_await update_indexes(p.tx, tbl, key_view(p.pk), KeyView{}, old_values, live ? indexed_values(p, KeyView{}, KeyView{}, row, is_static_slot) : DynamicArray<ColumnValue>{});
    }

    // The clustering keys of the live rows `deletions` may shadow: every row for a partition
    // deletion or when `all`, else the rows in each range.
    static coroutine::Task<DynamicArray<DynamicArray<U8>>> shadowed_row_keys(const PartitionState& p, const cells::PartitionDeletions& deletions, bool all) {
        DynamicArray<DynamicArray<U8>> keys;
        if (!p.clustering_page) {
            co_return keys;
        }
        const schema::Table* tbl  = p.tbl;
        auto                 tree = clustering_tree(p);
        auto                 end  = btree::end<StoredRecord>(tree);
        if (all || cells::is_written(deletions.partition)) {
            for (auto it = co_await btree::begin<StoredRecord>(tree); it != end; co_await it.advance()) {
                push_back(keys, copy_key(it.key()));
            }
            co_return keys;
        }
        for (const cells::RangeTombstone& rt : deletions.ranges) {
            auto it = rt.start.present ? co_await btree::find_it<StoredRecord, btree::SearchStrategy::FirstGreaterEqual>(tree, key_view(rt.start.key)) : co_await btree::begin<StoredRecord>(tree);
            for (; it != end; co_await it.advance()) {
                KeyView k = it.key();
                if (rt.end.present && compare_ck(tbl, k, key_view(rt.end.key)) == Ordering::Greater) {
                    break;
                }
                if (range_covers(tbl, rt, k)) {
                    push_back(keys, copy_key(k));
                }
            }
        }
        co_return keys;
    }

    static coroutine::Task<void> store_deletions(PartitionState& p) {
        if (!p.deleted_dirty || p.tbl->deletions_page == 0) {
            co_return;
        }
        auto tree = schema::deletions_btree(*p.tbl, p.tx);
        if (is_empty(p.deleted)) {
            co_await remove_record(tree, key_view(p.pk));
        } else {
            co_await put_record(tree, key_view(p.pk), encode_deletions_record(p.tbl, p.deleted));
        }
    }

    // Purges the partition's dead rows against its deletions, dropping those left empty.
    static void purge_dead_rows(PartitionState& p) {
        DynamicArray<DeadRow> kept;
        for (DeadRow& r : p.deleted.rows) {
            purge_row(p, r.row, schema::has_clustering_keys(*p.tbl) ? covering_deletion(p, key_view(r.ck)) : p.deleted.deletions.partition);
            if (cells::has_tombstones(r.row)) {
                push_back(kept, move(r));
            }
        }
        p.deleted_dirty = p.deleted_dirty || kept.length != p.deleted.rows.length;
        p.deleted.rows  = move(kept);
    }

    static coroutine::Task<void> reconcile_partition(PartitionState& p, const PartitionWrite& write, bool rewrite_all) {
        co_await load_partition(p);

        // Deletions first: every later merge in this write sees them.
        cells::PartitionDeletions added;
        if (cells::is_written(write.deletions.partition) && write.deletions.partition.ts_us > p.deleted.deletions.partition.ts_us) {
            p.deleted.deletions.partition = write.deletions.partition;
            added.partition               = write.deletions.partition;
            p.deleted_dirty               = true;
        }
        for (const cells::RangeTombstone& rt : write.deletions.ranges) {
            if (!cells::deletion_shadows(p.deleted.deletions.partition, rt.deletion.ts_us)) {
                cells::add_range_tombstone(p.deleted.deletions, rt);
                push_back(added.ranges, rt);
                p.deleted_dirty = true;
            }
        }
        S64 gc_before_ms  = p.gc_before_ms;
        U64 ranges_before = p.deleted.deletions.ranges.length;
        cells::purge_deletions(p.deleted.deletions, gc_before_ms);
        p.deleted_dirty = p.deleted_dirty || ranges_before != p.deleted.deletions.ranges.length;

        bool ck_less         = !schema::has_clustering_keys(*p.tbl);
        bool deletions_added = !cells::deletes_nothing(added);
        if (deletions_added || rewrite_all) {
            purge_dead_rows(p);
            if (ck_less) {
                if (write.rows.length == 0) {
                    co_await reconcile_and_store_row(p, KeyView{}, {});
                }
            } else {
                DynamicArray<DynamicArray<U8>> keys = co_await shadowed_row_keys(p, added, rewrite_all);
                for (const DynamicArray<U8>& k : keys) {
                    co_await reconcile_and_store_row(p, key_view(k), {});
                }
            }
        }
        for (const RowWrite& w : write.rows) {
            co_await reconcile_and_store_row(p, key_view(w.ck), w.row);
        }
        // @note the static row decides whether a partition whose last live row went stays
        if (!ck_less && (write.static_row || deletions_added || rewrite_all || p.row_removed)) {
            co_await reconcile_and_store_static(p, write.static_row);
        }
        co_await store_deletions(p);
    }

    static PartitionState make_partition_state(pager::WriteHandle tx, schema::Table* tbl, DynamicArray<U8> pk, S64 now_ms) {
        DynamicArray<const type::Type*> types;
        for (const schema::Column& col : tbl->cols) {
            push_back(types, &col.type);
        }
        return PartitionState{
            .tbl          = tbl,
            .tx           = tx,
            .now_ms       = now_ms,
            .gc_before_ms = now_ms - S64(tbl->options.gc_grace_seconds) * 1000,
            .pk           = move(pk),
            .live_slots   = liveness_slots(tbl),
            .types        = move(types),
        };
    }

    U64 max_stored_key_bytes(pager::ReadHandle tx) {
        return min(io::MAX_CQL_KEY_VALUE_BYTES, max_record_key_bytes(tx));
    }

    // @note names Cassandra's limit when the key exceeds it, and the storage's otherwise
    static AutoString8 key_length_error(U64 length, U64 limit) {
        U64 named = length > io::MAX_CQL_KEY_VALUE_BYTES ? io::MAX_CQL_KEY_VALUE_BYTES : limit;
        return fmt("Key length of %llu is longer than maximum of %llu", (unsigned long long)length, (unsigned long long)named);
    }

    static Optional<AutoString8> oversized_index_key(
        const schema::Table* tbl, const PartitionWrite& write, const cells::Row& row, TArrayView<const U8, U16> ck,
        U64 limit
    ) {
        DynamicArray<ColumnValue> values = row.values;
        key::fill_key_slots(*tbl, key_view(write.pk), ck, values);
        IndexKeyLength longest = longest_index_key(tbl, values, write.pk.length, ck.length);
        if (longest.length <= limit) {
            return {};
        }
        U64 value_length = longest.length - write.pk.length - ck.length;
        return fmt(
            "Cannot index value of size %llu for index %s (maximum allowed size=%llu)",
            (unsigned long long)value_length, longest.index->name.c_str,
            (unsigned long long)(max(limit, write.pk.length + ck.length) - write.pk.length - ck.length)
        );
    }

    Optional<AutoString8> oversized_key_error(pager::ReadHandle tx, const schema::Table* tbl, const PartitionWrite& write) {
        U64 limit = max_stored_key_bytes(tx);
        if (write.pk.length > limit) {
            return key_length_error(write.pk.length, limit);
        }
        for (const RowWrite& rw : write.rows) {
            if (rw.ck.length > limit) {
                return key_length_error(rw.ck.length, limit);
            }
        }
        if (tbl->indexes.length == 0) {
            return {};
        }
        for (const RowWrite& rw : write.rows) {
            if (Optional<AutoString8> error = oversized_index_key(tbl, write, rw.row, {rw.ck.ptr, U16(rw.ck.length)}, limit)) {
                return error;
            }
        }
        if (write.static_row) {
            return oversized_index_key(tbl, write, *write.static_row, TArrayView<const U8, U16>(nullptr, 0), limit);
        }
        return {};
    }

    coroutine::Task<void> apply_partition_write(pager::WriteHandle tx, schema::Table* tbl, const PartitionWrite& write, S64 now_ms) {
        PartitionState p = make_partition_state(tx, tbl, write.pk, now_ms);
        co_await reconcile_partition(p, write, false);
    }

    coroutine::Task<cells::Row> read_live_row(pager::ReadHandle tx, const schema::Table* tbl, TArrayView<const U8, U16> pk, TArrayView<const U8, U16> ck, S64 now_ms) {
        cells::Row row;
        co_await read_row(tx, tbl, co_await find_row(tx, *tbl, pk, ck), now_ms, row, true);
        co_return row;
    }

    coroutine::Task<Optional<LiveRow>> read_first_live_row(
        pager::ReadHandle tx, const schema::Table* tbl, TArrayView<const U8, U16> pk, S64 now_ms
    ) {
        RowSource source = co_await find_row(tx, *tbl, pk, KeyView{});
        if (source.partition.length == 0) {
            co_return Optional<LiveRow>{};
        }
        DynamicArray<U64> live_slots = liveness_slots(tbl);
        auto              rows       = schema::clustering_btree(*tbl, tx, co_await clustering_page(tx, source.partition));
        for (auto it = co_await btree::begin<StoredRecord>(rows); it != btree::end<StoredRecord>(rows); co_await it.advance()) {
            source.clustering_key = it.key();
            source.row            = *it;
            cells::Row row;
            co_await read_row(tx, tbl, source, now_ms, row, true);
            if (cells::row_liveness(row, TArrayView<const U64, U64>(live_slots.ptr, live_slots.length), now_ms).live) {
                co_return LiveRow{.ck = copy_key(source.clustering_key), .row = move(row)};
            }
        }
        co_return Optional<LiveRow>{};
    }

    coroutine::Task<void> purge_dropped_cells(pager::WriteHandle tx, schema::Table* tbl, S64 now_ms) {
        DynamicArray<DynamicArray<U8>> keys;
        {
            auto partitions = schema::partition_btree(*tbl, tx);
            for (auto it = co_await btree::begin<StoredRecord>(partitions); it != btree::end<StoredRecord>(partitions); co_await it.advance()) {
                push_back(keys, copy_key(it.key()));
            }
        }
        // @note a partition in both trees is rewritten twice, which changes nothing the second time
        if (tbl->deletions_page != 0) {
            auto deletions = schema::deletions_btree(*tbl, tx);
            for (auto it = co_await btree::begin<StoredRecord>(deletions); it != btree::end<StoredRecord>(deletions); co_await it.advance()) {
                push_back(keys, copy_key(it.key()));
            }
        }
        for (DynamicArray<U8>& pk : keys) {
            PartitionState p = make_partition_state(tx, tbl, move(pk), now_ms);
            co_await reconcile_partition(p, PartitionWrite{}, true);
        }
    }
}
