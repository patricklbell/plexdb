module;
#include <coroutine>

module cql.engine.storage.partition;

import plexdb.blob;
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
    using KeyView = TArrayView<const U8, U16>;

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

    struct Cursor {
        const DynamicArray<U8>& buf;
        U64                     off = 0;
    };

    template<typename T>
    static T take(Cursor& c) {
        T v{};
        os::memory_copy(&v, c.buf.ptr + c.off, sizeof(T));
        c.off += sizeof(T);
        return v;
    }

    static DynamicArray<U8> take_key(Cursor& c) {
        U16 len = take<U16>(c);
        return copy_key(KeyView(c.buf.ptr + c.off, len));
    }

    static cells::ClusteringBound take_bound(Cursor& c) {
        U8                     bits = take<U8>(c);
        cells::ClusteringBound b{.present = (bits & 1) != 0, .inclusive = (bits & 2) != 0, .key = take_key(c)};
        c.off += b.key.length;
        return b;
    }

    static coroutine::Task<cells::Row> take_row(Cursor& c, const schema::Table* tbl, S64 now_ms) {
        auto r_fn = [&c](U8* dst, U64 size) -> coroutine::Task<void> {
            os::memory_copy(dst, c.buf.ptr + c.off, size);
            c.off += size;
            co_return;
        };
        cells::Row    row    = cells::empty_row(tbl->cols.length);
        io::RowHeader header = co_await io::read_row_header(io::to_reader(r_fn));
        row.marker           = header.marker;
        row.deletion         = header.deletion;
        U64 column_count     = take<U64>(c);
        U64 mask_words       = ceil_div(column_count, io::MASK_BIT_COUNT);
        U64 mask_off         = c.off;
        c.off += mask_words * io::MASK_BYTE_COUNT;
        for (U64 ci = 0; ci < column_count; ci++) {
            U64 word = os::memory_cast<U64>(c.buf.ptr + mask_off + (ci / io::MASK_BIT_COUNT) * io::MASK_BYTE_COUNT);
            if ((word & (1_u64 << (ci % io::MASK_BIT_COUNT))) == 0) {
                continue;
            }
            if (type::is_multi_cell(tbl->cols[ci].type)) {
                cells::set_elements(row, ci, cells::decode_elements(c.buf.ptr + c.off, tbl->cols[ci].type), tbl->cols[ci].type, now_ms);
                c.off += cells::stored_elements_size(c.buf.ptr + c.off);
                continue;
            }
            cells::CellHeader cell = co_await io::read_cell_header(io::to_reader(r_fn));
            if (!cells::is_tombstone(cell) && !cells::has_stored_value(cell) && ci < row.values.length) {
                row.values[ci] = ColumnValue{Empty{}};
            }
            if (cells::has_stored_value(cell)) {
                U64 size = codec::stored_size(c.buf.ptr + c.off, tbl->cols[ci].type);
                if (ci < row.values.length) {
                    row.values[ci] = codec::decode_stored(c.buf.ptr + c.off, size, tbl->cols[ci].type);
                }
                c.off += size;
            }
            if (ci < row.cells.length) {
                row.cells[ci] = cell;
            }
        }
        co_return row;
    }

    static coroutine::Task<StoredDeletions> decode_deletions_record(const schema::Table* tbl, const DynamicArray<U8>& buf, S64 now_ms) {
        StoredDeletions d;
        Cursor          c{.buf = buf};
        U8              flags = take<U8>(c);
        if ((flags & RECORD_PARTITION_DELETED) != 0) {
            d.deletions.partition.ts_us         = take<S64>(c);
            d.deletions.partition.deleted_at_ms = take<S64>(c);
        }
        U32 range_count = take<U32>(c);
        for (U32 i = 0; i < range_count; i++) {
            cells::RangeTombstone rt;
            rt.start                  = take_bound(c);
            rt.end                    = take_bound(c);
            rt.deletion.ts_us         = take<S64>(c);
            rt.deletion.deleted_at_ms = take<S64>(c);
            push_back(d.deletions.ranges, move(rt));
        }
        if ((flags & RECORD_HAS_STATIC) != 0) {
            d.static_row = co_await take_row(c, tbl, now_ms);
        }
        U32 row_count = take<U32>(c);
        for (U32 i = 0; i < row_count; i++) {
            DeadRow r;
            r.ck = take_key(c);
            c.off += r.ck.length;
            r.row = co_await take_row(c, tbl, now_ms);
            push_back(d.rows, move(r));
        }
        co_return d;
    }

    // ========================================================================
    // partition state
    // ========================================================================
    struct PartitionState {
        schema::Table*                   tbl;
        pager::WriteHandle               tx;
        S64                              now_ms;
        S64                              gc_before_ms;
        DynamicArray<U8>                 pk;
        DynamicArray<ColumnValue>        key_values; // partition-key slots set
        DynamicArray<U64>                live_slots;
        DynamicArray<const type::Type*>  types; // one per slot
        Optional<schema::PartitionEntry> entry;
        U64                              deletions_page = 0; // 0: no record stored
        StoredDeletions                  deleted;
        bool                             deleted_dirty = false;
        bool                             row_removed   = false;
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

    static schema::ClusteringBTree<pager::WriteHandle> clustering_tree(const PartitionState& p) {
        return {p.tx, p.entry->data_page, schema::make_clustering_key_policy(*p.tbl), btree::FixedValuePolicy<sizeof(U64)>{}};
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

    static void keep_slots(const schema::Table* tbl, cells::Row& row, bool (*keep)(const schema::Table*, U64)) {
        for (U64 ci = 0; ci < row.cells.length; ci++) {
            if (!keep(tbl, ci)) {
                row.cells[ci]    = {};
                row.values[ci]   = ColumnValue{Null{}};
                row.elements[ci] = {};
            }
        }
    }

    // The values an index sees for a row: its key and the live values of the slots `keep` accepts.
    struct IndexView {
        DynamicArray<ColumnValue> values;
        DynamicArray<bool>        present;
    };

    // @note a static row's index entries carry no key column: its index keys hold no clustering key
    static IndexView index_view(const PartitionState& p, KeyView ck, const cells::Row& row, bool (*keep)(const schema::Table*, U64), bool with_keys) {
        IndexView v;
        resize(v.values, p.tbl->cols.length);
        resize(v.present, p.tbl->cols.length);
        DynamicArray<ColumnValue> ck_values = key::decode_clustering(*p.tbl, ck);
        for (U64 ci = 0; ci < p.tbl->cols.length; ci++) {
            const schema::Column& col = p.tbl->cols[ci];
            if (!with_keys && col.key_kind != schema::KeyKind::None) {
                v.values[ci] = ColumnValue{Null{}};
            } else if (col.key_kind == schema::KeyKind::PartitionKey) {
                v.values[ci] = p.key_values[ci];
            } else if (col.key_kind == schema::KeyKind::ClusteringKey && col.key_position < ck_values.length) {
                v.values[ci] = ck_values[col.key_position];
            } else if (keep(p.tbl, ci) && cells::is_live(row.cells[ci], p.now_ms)) {
                v.values[ci] = row.values[ci];
            } else {
                v.values[ci] = ColumnValue{Null{}};
            }
            v.present[ci] = !type_matches_tag<Null>(v.values[ci]);
        }
        return v;
    }

    static coroutine::Task<void> load_partition(PartitionState& p) {
        auto partitions = schema::partition_btree(*p.tbl, p.tx);
        p.entry         = co_await btree::tfind<schema::PartitionEntry>(partitions, key_view(p.pk));
        if (p.tbl->deletions_page == 0) {
            co_return;
        }
        auto          deletions = schema::deletions_btree(*p.tbl, p.tx);
        Optional<U64> page      = co_await btree::tfind<U64>(deletions, key_view(p.pk));
        if (!page) {
            co_return;
        }
        p.deletions_page = *page;
        blob::BlobDynamicPaged<pager::WriteHandle> b;
        co_await blob::load(b, p.tx, *page);
        DynamicArray<U8> buf;
        resize(buf, b.size_bytes);
        co_await blob::get(b, buf.ptr, buf.length, 0);
        p.deleted = co_await decode_deletions_record(p.tbl, buf, p.now_ms);
    }

    // Fills key_values from the stored partition key when the write did not supply them.
    static coroutine::Task<void> load_key_values(PartitionState& p) {
        bool missing = false;
        for (U64 pk_ci : p.tbl->partition_key_col_indices) {
            missing = missing || type_matches_tag<Null>(p.key_values[pk_ci]);
        }
        if (!missing || !p.entry) {
            co_return;
        }
        bool       ck_less = !schema::has_clustering_keys(*p.tbl);
        cells::Row stored  = co_await read_row_cells(p.tx, p.tbl, ck_less ? p.entry->data_page : 0, ck_less ? 0 : p.entry->static_page);
        for (U64 pk_ci : p.tbl->partition_key_col_indices) {
            p.key_values[pk_ci] = stored.values[pk_ci];
        }
    }

    static coroutine::Task<void> create_partition(PartitionState& p) {
        schema::PartitionEntry entry{.data_page = 0, .static_page = 0};
        if (schema::has_clustering_keys(*p.tbl)) {
            entry.data_page = co_await btree::create_paged(p.tx, schema::make_clustering_key_policy(*p.tbl), btree::FixedValuePolicy<sizeof(U64)>{});
            cells::Row keys = cells::empty_row(p.tbl->cols.length);
            keys.values     = p.key_values;
            co_await rewrite_static(p.tx, entry, p.tbl, keys);
        }
        auto partitions = schema::partition_btree(*p.tbl, p.tx);
        co_await btree::tinsert(partitions, key_view(p.pk), entry);
        p.entry = entry;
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

    static coroutine::Task<Optional<U64>> find_row_page(const PartitionState& p, KeyView ck) {
        if (!p.entry) {
            co_return Optional<U64>{};
        }
        if (!schema::has_clustering_keys(*p.tbl)) {
            co_return Optional<U64>{p.entry->data_page};
        }
        auto tree = clustering_tree(p);
        co_return co_await btree::tfind<U64>(tree, ck);
    }

    // Reconciles `update` with the row at `ck` (or only purges it when empty), then stores it with the
    // live rows, with the partition's deletions, or nowhere.
    static coroutine::Task<void> reconcile_and_store_row(PartitionState& p, KeyView ck, Optional<cells::Row> update) {
        schema::Table* tbl         = p.tbl;
        bool           ck_less     = !schema::has_clustering_keys(*tbl);
        Optional<U64>  page        = co_await find_row_page(p, ck);
        cells::Row     row         = page ? co_await read_row_cells(p.tx, tbl, *page, 0, ck) : cells::empty_row(tbl->cols.length);
        IndexView      old_view    = page ? index_view(p, ck, row, is_regular_slot, true) : IndexView{};
        U64            static_page = ck_less ? 0 : (p.entry ? p.entry->static_page : 0);

        keep_slots(tbl, row, is_regular_slot);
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
            if (!p.entry) {
                co_await create_partition(p);
                static_page = ck_less ? 0 : p.entry->static_page;
            }
            for (U64 pk_ci : tbl->partition_key_col_indices) {
                row.values[pk_ci] = p.key_values[pk_ci];
            }
            U64 written = co_await write_row_blob(p.tx, tbl, row, io::make_row_header(row, alive), page ? *page : 0);
            if (!page && !ck_less) {
                auto tree = clustering_tree(p);
                co_await btree::tinsert(tree, ck, written);
            } else if (!page) {
                p.entry->data_page = written;
                auto partitions    = schema::partition_btree(*tbl, p.tx);
                co_await btree::tinsert(partitions, key_view(p.pk), *p.entry);
            }
            IndexView new_view = index_view(p, ck, row, is_regular_slot, true);
            co_await update_indexes(p.tx, tbl, key_view(p.pk), ck, schema::IndexEntry{static_page, written}, old_view.values, old_view.present, new_view.values, new_view.present);
            co_return;
        }

        if (page) {
            p.row_removed = true;
            co_await remove_blob(p.tx, *page);
            if (ck_less) {
                auto partitions = schema::partition_btree(*tbl, p.tx);
                co_await btree::remove(partitions, key_view(p.pk));
                p.entry = {};
            } else {
                auto tree = clustering_tree(p);
                co_await btree::remove(tree, ck);
            }
            co_await update_indexes(p.tx, tbl, key_view(p.pk), ck, schema::IndexEntry{0, 0}, old_view.values, old_view.present, {}, {});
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
        schema::Table* tbl = p.tbl;
        cells::Row     row = p.entry ? co_await read_row_cells(p.tx, tbl, 0, p.entry->static_page) : cells::empty_row(tbl->cols.length);
        keep_slots(tbl, row, is_static_slot);
        IndexView old_view = p.entry ? index_view(p, NO_CK_BYTES, row, is_static_slot, false) : IndexView{};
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
        if (live && !p.entry) {
            co_await create_partition(p);
        }
        bool has_rows = false;
        if (p.entry) {
            auto tree  = clustering_tree(p);
            auto first = co_await btree::begin<U64>(tree);
            has_rows   = first != btree::end<U64>(tree);
        }
        if (p.entry && !live && !has_rows) {
            co_await remove_blob(p.tx, p.entry->static_page);
            auto partitions = schema::partition_btree(*tbl, p.tx);
            co_await btree::remove(partitions, key_view(p.pk));
            p.entry = {};
        }
        if (p.entry) {
            for (U64 pk_ci : tbl->partition_key_col_indices) {
                row.values[pk_ci] = p.key_values[pk_ci];
            }
            co_await rewrite_static(p.tx, *p.entry, tbl, row);
        } else if (cells::has_tombstones(row)) {
            p.deleted.static_row = move(row);
            p.deleted_dirty      = true;
        }
        IndexView new_view = p.entry && live ? index_view(p, NO_CK_BYTES, row, is_static_slot, false) : IndexView{};
        co_await update_indexes(p.tx, tbl, key_view(p.pk), NO_CK_BYTES, schema::IndexEntry{p.entry ? p.entry->static_page : 0, 0}, old_view.values, old_view.present, new_view.values, new_view.present);
    }

    // The clustering keys of the live rows `deletions` may shadow: every row for a partition
    // deletion or when `all`, else the rows in each range.
    static coroutine::Task<DynamicArray<DynamicArray<U8>>> shadowed_row_keys(const PartitionState& p, const cells::PartitionDeletions& deletions, bool all) {
        DynamicArray<DynamicArray<U8>> keys;
        if (!p.entry || !schema::has_clustering_keys(*p.tbl)) {
            co_return keys;
        }
        const schema::Table* tbl  = p.tbl;
        auto                 tree = clustering_tree(p);
        auto                 end  = btree::end<U64>(tree);
        if (all || cells::is_written(deletions.partition)) {
            for (auto it = co_await btree::begin<U64>(tree); it != end; co_await it.advance()) {
                push_back(keys, copy_key(it.key()));
            }
            co_return keys;
        }
        for (const cells::RangeTombstone& rt : deletions.ranges) {
            auto it = rt.start.present ? co_await btree::find_it<U64, btree::SearchStrategy::FirstGreaterEqual>(tree, key_view(rt.start.key)) : co_await btree::begin<U64>(tree);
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
            if (p.deletions_page != 0) {
                co_await remove_blob(p.tx, p.deletions_page);
                co_await btree::remove(tree, key_view(p.pk));
            }
            co_return;
        }
        DynamicArray<U8> buf  = encode_deletions_record(p.tbl, p.deleted);
        U64              page = co_await write_blob_in_place(p.tx, p.deletions_page, buf.ptr, buf.length);
        if (p.deletions_page == 0) {
            co_await btree::tinsert(tree, key_view(p.pk), page);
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
        co_await load_key_values(p);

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
                if (p.entry && write.rows.length == 0) {
                    co_await reconcile_and_store_row(p, NO_CK_BYTES, {});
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

    static PartitionState make_partition_state(pager::WriteHandle tx, schema::Table* tbl, DynamicArray<U8> pk, DynamicArray<ColumnValue> key_values, S64 now_ms) {
        DynamicArray<const type::Type*> types;
        for (const schema::Column& col : tbl->cols) {
            push_back(types, &col.type);
        }
        return PartitionState{
            .tbl            = tbl,
            .tx             = tx,
            .now_ms         = now_ms,
            .gc_before_ms   = now_ms - S64(tbl->options.gc_grace_seconds) * 1000,
            .pk             = move(pk),
            .key_values     = key_values.length == tbl->cols.length ? move(key_values) : cells::empty_row(tbl->cols.length).values,
            .live_slots     = liveness_slots(tbl),
            .types          = move(types),
            .entry          = {},
            .deletions_page = 0,
            .deleted        = {},
            .deleted_dirty  = false,
            .row_removed    = false,
        };
    }

    U64 max_stored_key_bytes(pager::ReadHandle tx) {
        constexpr U16 value_bytes = U16(max(sizeof(schema::PartitionEntry), max(sizeof(schema::IndexEntry), sizeof(U64))));
        return min(io::MAX_CQL_KEY_VALUE_BYTES, U64(btree::max_varlen_key_bytes(U32(pager::page_size(*tx.pager)), value_bytes)));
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
        for (U64 pk_ci : tbl->partition_key_col_indices) {
            values[pk_ci] = write.key_values[pk_ci];
        }
        DynamicArray<ColumnValue> ck_values = key::decode_clustering(*tbl, ck);
        for (U64 i = 0; i < ck_values.length; i++) {
            values[tbl->clustering_key_col_indices[i]] = move(ck_values[i]);
        }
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
        PartitionState p = make_partition_state(tx, tbl, write.pk, write.key_values, now_ms);
        co_await reconcile_partition(p, write, false);
    }

    coroutine::Task<cells::Row> read_live_row(pager::ReadHandle tx, const schema::Table* tbl, TArrayView<const U8, U16> pk, TArrayView<const U8, U16> ck) {
        auto                             partitions = schema::partition_btree(*tbl, tx);
        Optional<schema::PartitionEntry> entry      = co_await btree::tfind<schema::PartitionEntry>(partitions, pk);
        if (!entry) {
            co_return cells::empty_row(tbl->cols.length);
        }
        if (!schema::has_clustering_keys(*tbl)) {
            co_return co_await read_row_cells(tx, tbl, entry->data_page, 0);
        }
        schema::ClusteringBTree<pager::ReadHandle> tree{tx, entry->data_page, schema::make_clustering_key_policy(*tbl), btree::FixedValuePolicy<sizeof(U64)>{}};
        Optional<U64>                              page = ck.length > 0 ? co_await btree::tfind<U64>(tree, ck) : Optional<U64>{};
        co_return co_await read_row_cells(tx, tbl, page ? *page : 0, entry->static_page, ck);
    }

    coroutine::Task<Optional<LiveRow>> read_first_live_row(
        pager::ReadHandle tx, const schema::Table* tbl, TArrayView<const U8, U16> pk, S64 now_ms
    ) {
        auto                             partitions = schema::partition_btree(*tbl, tx);
        Optional<schema::PartitionEntry> entry      = co_await btree::tfind<schema::PartitionEntry>(partitions, pk);
        if (!entry || !schema::has_clustering_keys(*tbl)) {
            co_return Optional<LiveRow>{};
        }
        DynamicArray<U64>                          live_slots = liveness_slots(tbl);
        schema::ClusteringBTree<pager::ReadHandle> tree{tx, entry->data_page, schema::make_clustering_key_policy(*tbl), btree::FixedValuePolicy<sizeof(U64)>{}};
        for (auto it = co_await btree::begin<U64>(tree); it != btree::end<U64>(tree); co_await it.advance()) {
            DynamicArray<U8> ck  = copy_key(it.key());
            cells::Row       row = co_await read_row_cells(tx, tbl, *it, entry->static_page, key_view(ck));
            if (cells::row_liveness(row, TArrayView<const U64, U64>(live_slots.ptr, live_slots.length), now_ms).live) {
                co_return LiveRow{.ck = move(ck), .row = move(row)};
            }
        }
        co_return Optional<LiveRow>{};
    }

    coroutine::Task<void> purge_dropped_cells(pager::WriteHandle tx, schema::Table* tbl, S64 now_ms) {
        DynamicArray<DynamicArray<U8>> keys;
        {
            auto partitions = schema::partition_btree(*tbl, tx);
            for (auto it = co_await btree::begin<schema::PartitionEntry>(partitions); it != btree::end<schema::PartitionEntry>(partitions); co_await it.advance()) {
                push_back(keys, copy_key(it.key()));
            }
        }
        // @note a partition in both trees is rewritten twice, which changes nothing the second time
        if (tbl->deletions_page != 0) {
            auto deletions = schema::deletions_btree(*tbl, tx);
            for (auto it = co_await btree::begin<U64>(deletions); it != btree::end<U64>(deletions); co_await it.advance()) {
                push_back(keys, copy_key(it.key()));
            }
        }
        for (DynamicArray<U8>& pk : keys) {
            PartitionState p = make_partition_state(tx, tbl, move(pk), {}, now_ms);
            co_await reconcile_partition(p, PartitionWrite{}, true);
        }
    }
}
