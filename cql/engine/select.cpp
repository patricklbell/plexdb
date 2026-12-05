module;
#include <coroutine>
#include <cstring>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.select;

import plexdb.btree;
import plexdb.btree.types;
import plexdb.os;
import plexdb.support.sort;

import cql.column_types;
import cql.engine.io;
import cql.engine.it;
import cql.engine.key;
import cql.engine.lookup;
import cql.engine.planner;
import cql.engine.rows;
import cql.engine.system_schema;
import cql.engine.types;
import cql.engine.virtual_table;

using namespace cql::column_types;

namespace cql::engine {
    // ========================================================================
    // system tables
    // ========================================================================
    // Rebuilds slot `idx` from build_fn only when the schema has changed since it was last
    // cached. Returns a copy, which may be filtered and projected in place.
    static VirtualRows cached_virtual_rows(VirtualTables& vt, const schema::Schema& schema, U64 idx, auto&& build_fn) {
        VirtualTableCacheEntry& entry = vt.cache[idx];
        if (entry.schema_version != schema.version) {
            entry.rows           = build_fn();
            entry.schema_version = schema.version;
        }
        return entry.rows;
    }

    // @todo in cassandra the schema is stored in the database directly, this is probably a good idea in future
    static Optional<VirtualRows> try_system_select(VirtualTables& vt, schema::Schema& schema, String8 keyspace, String8 table) {
        if (keyspace == "system") {
            if (table == "local") {
                return cached_virtual_rows(vt, schema, 0, [&] { return create_system_local(vt.native_port, schema); });
            }
            if (table == "peers") {
                return cached_virtual_rows(vt, schema, 1, [&] { return create_system_peers(); });
            }
            if (table == "peers_v2") {
                return cached_virtual_rows(vt, schema, 2, [&] { return create_system_peers_v2(); });
            }
        }
        if (keyspace == "system_schema") {
            if (table == "keyspaces") {
                return cached_virtual_rows(vt, schema, 3, [&] { return create_schema_keyspaces(schema); });
            }
            if (table == "tables") {
                return cached_virtual_rows(vt, schema, 4, [&] { return create_schema_tables(schema); });
            }
            if (table == "columns") {
                return cached_virtual_rows(vt, schema, 5, [&] { return create_schema_columns(schema); });
            }
            if (table == "views") {
                return cached_virtual_rows(vt, schema, 6, [&] { return create_schema_views(schema); });
            }
            if (table == "indexes") {
                return cached_virtual_rows(vt, schema, 7, [&] { return create_schema_indexes(schema); });
            }
            if (table == "triggers") {
                return cached_virtual_rows(vt, schema, 8, [&] { return create_schema_triggers(schema); });
            }
            if (table == "dropped_columns") {
                return cached_virtual_rows(vt, schema, 9, [&] { return create_schema_dropped_columns(schema); });
            }
            if (table == "types") {
                return cached_virtual_rows(vt, schema, 10, [&] { return create_schema_types(schema); });
            }
            if (table == "functions") {
                return cached_virtual_rows(vt, schema, 11, [&] { return create_schema_functions(schema); });
            }
            if (table == "aggregates") {
                return cached_virtual_rows(vt, schema, 12, [&] { return create_schema_aggregates(schema); });
            }
        }
        if (keyspace == "system_virtual_schema") {
            if (table == "keyspaces") {
                return cached_virtual_rows(vt, schema, 13, [&] { return create_virtual_schema_keyspaces(); });
            }
            if (table == "tables") {
                return cached_virtual_rows(vt, schema, 14, [&] { return create_virtual_schema_tables(); });
            }
            if (table == "columns") {
                return cached_virtual_rows(vt, schema, 15, [&] { return create_virtual_schema_columns(); });
            }
        }
        return {};
    }

    // @note only text-column equality is applied; other predicate shapes pass through.
    static void apply_virtual_where(VirtualRows& vr, const WhereClause& where, const EvalContext& ctx) {
        auto matches_row = [&](const VirtualRow& row) -> bool {
            for (const auto& rel : where.relations) {
                bool ok = visit(rel.value, [&](const auto& r) -> bool {
                    using RT = RemoveCVRef<decltype(r)>;
                    if constexpr (SameAs<RT, WhereClause::ColumnExpressionRelation>) {
                        if (r.operator_ != Operator::eq) {
                            return true;
                        }
                        U64 col_idx = MAX_U64;
                        for (U64 i = 0; i < vr.columns.length; i++) {
                            if (vr.columns[i].name == String8(r.column.identifier.c_str, r.column.identifier.length)) {
                                col_idx = i;
                                break;
                            }
                        }
                        if (col_idx == MAX_U64) {
                            return true;
                        }
                        Evaluated eval = evaluate(r.value, ctx);
                        if (!type_matches_tag<Literal>(eval.value)) {
                            return true;
                        }
                        const auto& con = get<Literal>(eval.value);
                        if (col_idx >= row.values.length) {
                            return false;
                        }
                        const ColumnValue& cv = row.values[col_idx];
                        if (type_matches_tag<AutoString8>(cv) && type_matches_tag<AutoString8>(con.value)) {
                            return String8(get<AutoString8>(cv)) == String8(get<AutoString8>(con.value));
                        }
                        return true;
                    } else {
                        return true;
                    }
                });
                if (!ok) {
                    return false;
                }
            }
            return true;
        };
        DynamicArray<VirtualRow> kept;
        for (auto& row : vr.rows) {
            if (matches_row(row)) {
                push_back(kept, move(row));
            }
        }
        vr.rows = move(kept);
    }

    // @note `decode_to_s32` distinguishes ColumnValue's storage tag for the integer-shaped
    // CQL types: int/date are tagged S32, the rest (incl. smallint/tinyint) tag as S64.
    struct IntConvType {
        type::Basic type;
        U8          bytes;
        bool        decode_to_s32;
    };
    static constexpr IntConvType kIntConvTypes[] = {
        {   type::Basic::bigint, 8, false},
        {type::Basic::timestamp, 8, false},
        {  type::Basic::counter, 8, false},
        {     type::Basic::time, 8, false},
        {     type::Basic::int_, 4,  true},
        {     type::Basic::date, 4,  true},
        { type::Basic::smallint, 2, false},
        {  type::Basic::tinyint, 1, false},
    };

    static Optional<IntConvType> int_conv_for(type::Basic t) {
        for (const auto& e : kIntConvTypes) {
            if (e.type == t) {
                return e;
            }
        }
        return {};
    }

    static U64 read_be_u64(const U8* src, U64 n) {
        U64 acc = 0;
        for (U64 i = 0; i < n; i++) {
            acc = (acc << 8) | src[i];
        }
        return acc;
    }

    static void write_be_u64(U8* dst, U64 v, U64 n) {
        for (U64 i = 0; i < n; i++) {
            dst[n - 1 - i] = static_cast<U8>((v >> (i * 8)) & 0xff);
        }
    }

    static S64 sign_extend_be(U64 raw, U64 bytes) {
        U64 width = bytes * 8;
        U64 sign  = 1ULL << (width - 1);
        if (raw & sign) {
            raw |= ~((1ULL << width) - 1ULL);
        }
        return static_cast<S64>(raw);
    }

    // @note returns Null on a type mismatch (e.g. wrong blob length, unsupported pair).
    static ColumnValue apply_typed_conversion(ColumnValue v, type::Basic from, type::Basic to) {
        if (type_matches_tag<Null>(v) || from == to) {
            return v;
        }
        if (to == type::Basic::blob) {
            auto info = int_conv_for(from);
            if (!info) {
                return ColumnValue{Null{}};
            }
            S64 iv;
            if (type_matches_tag<S64>(v)) {
                iv = get<S64>(v);
            } else if (type_matches_tag<S32>(v)) {
                iv = S64(get<S32>(v));
            } else {
                return ColumnValue{Null{}};
            }
            DynamicArray<U8> buf;
            resize(buf, U64(info->bytes));
            write_be_u64(buf.ptr, static_cast<U64>(iv), info->bytes);
            return ColumnValue{Blob{move(buf)}};
        }
        if (from == type::Basic::blob && type_matches_tag<Blob>(v)) {
            auto info = int_conv_for(to);
            if (!info) {
                return ColumnValue{Null{}};
            }
            const auto& blob = get<Blob>(v);
            if (blob.value.length != info->bytes) {
                return ColumnValue{Null{}};
            }
            S64 iv = sign_extend_be(read_be_u64(blob.value.ptr, info->bytes), info->bytes);
            return info->decode_to_s32 ? ColumnValue{static_cast<S32>(iv)} : ColumnValue{iv};
        }
        return ColumnValue{Null{}};
    }

    static ColumnValue apply_conversion_stack(ColumnValue v, const DynamicArray<planner::SelectOp::Conversion>& conversions) {
        for (const auto& c : conversions) {
            v = apply_typed_conversion(move(v), c.from, c.to);
        }
        return v;
    }

    // Convert a registry-result Evaluated into a ColumnValue narrowed to the
    // declared SELECT-projection return type. The registry returns Evaluated
    // values whose inner Literal uses S64/F64/etc.; the projection frame
    // expects S32/S16/F32 for the corresponding narrower CQL types.
    static ColumnValue narrow_evaluated(const Evaluated& e, type::Basic target) {
        if (type_matches_tag<ColumnValue>(e.value)) {
            return get<ColumnValue>(e.value);
        }
        if (!type_matches_tag<Literal>(e.value)) {
            return ColumnValue{Null{}};
        }
        return visit(get<Literal>(e.value).value, [&](const auto& v) -> ColumnValue {
            using T = Decay<decltype(v)>;
            if constexpr (SameAs<T, Null> || SameAs<T, Unset>) {
                return ColumnValue{Null{}};
            } else if constexpr (SameAs<T, S64>) {
                if (target == type::Basic::int_ || target == type::Basic::date) {
                    return ColumnValue{S32(v)};
                }
                if (target == type::Basic::smallint) {
                    return ColumnValue{S16(v)};
                }
                if (target == type::Basic::tinyint) {
                    return ColumnValue{U8(S8(v))};
                }
                return ColumnValue{v};
            } else if constexpr (SameAs<T, F64>) {
                if (target == type::Basic::float_) {
                    return ColumnValue{F32(v)};
                }
                return ColumnValue{v};
            } else if constexpr (SameAs<T, bool>) {
                return ColumnValue{U8(v ? 1 : 0)};
            } else if constexpr (SameAs<T, Hex>) {
                Blob b{};
                b.value = v.value;
                return ColumnValue{move(b)};
            } else {
                return ColumnValue{v};
            }
        });
    }

    // ========================================================================
    // select
    //   Every SELECT runs one pipeline. A source finds rows and skips expired ones; the pipeline
    //   filters each live row, then streams it to the sink, keeps it for sorting, or counts it.
    // ========================================================================

    // What a source decodes from each row.
    enum class RowRead : U8 {
        Nothing,           // liveness only: COUNT(*) without a filter
        Values,            // column values
        ValuesAndCellMeta, // column values and per-cell TTL/writetime
    };

    enum class SelectOutput : U8 {
        Stream, // each row goes to the sink as it is read
        Sorted, // PK IN with ORDER BY: partitions are read in IN order, so rows are sorted first
        Count,  // COUNT(*): one row holding the number of rows
    };

    // A stored row, decoded. A source reuses one for every row it reads.
    struct StoredRow {
        DynamicArray<ColumnValue>                values; // by table column
        DynamicArray<bool>                       present;
        DynamicArray<Optional<io::CellMetadata>> cell_meta;
        DynamicArray<U8>                         clustering_key; // read for sorted output only
    };

    struct SortedRow {
        DynamicArray<U8>          clustering_key;
        DynamicArray<ColumnValue> values;
    };

    struct SelectPipeline {
        const schema::Table*       table;
        const planner::SelectPlan* plan; // projection.ops has one op per result column
        EvalContext                ctx;
        SelectOutput               output;
        RowRead                    read;
        U64                        limit;
        S64                        now_unix_ms;
        RowSink                    sink;
        DynamicArray<bool>         moves_value; // per op; see `movable_ops`
        U64                        accepted  = 0;
        DynamicArray<ColumnValue>  projected = {};
        DynamicArray<SortedRow>    sorted    = {};
    };

    static bool reads_cell_meta(const planner::ProjectionPlan& projection) {
        for (const auto& op : projection.ops) {
            if (type_matches_tag<planner::SelectOp::TtlOf>(op.value) || type_matches_tag<planner::SelectOp::WritetimeOf>(op.value)) {
                return true;
            }
        }
        return false;
    }

    // @profile a column selector moves its value out of the stored row, instead of copying it,
    // when no later selector reads that column. Token and function selectors may read any column,
    // so they disable moving.
    static DynamicArray<bool> movable_ops(const DynamicArray<planner::SelectOp>& ops) {
        DynamicArray<bool> moves;
        resize(moves, ops.length);
        for (const auto& op : ops) {
            if (type_matches_tag<planner::SelectOp::Token>(op.value) || type_matches_tag<planner::SelectOp::FuncCall>(op.value)) {
                return moves;
            }
        }
        for (U64 i = 0; i < ops.length; i++) {
            if (!type_matches_tag<planner::SelectOp::ColumnRef>(ops[i].value) || ops[i].conversions.length > 0) {
                continue;
            }
            U64  col        = get<planner::SelectOp::ColumnRef>(ops[i].value).col_idx;
            bool read_later = false;
            for (U64 j = i + 1; j < ops.length; j++) {
                read_later |= type_matches_tag<planner::SelectOp::ColumnRef>(ops[j].value) && get<planner::SelectOp::ColumnRef>(ops[j].value).col_idx == col;
            }
            moves[i] = !read_later;
        }
        return moves;
    }

    static ColumnValue select_value(const SelectPipeline& p, const planner::SelectOp& op, bool move_value, StoredRow& row) {
        const schema::Table& tbl = *p.table;
        return visit(op.value, [&](const auto& o) -> ColumnValue {
            using OT = RemoveCVRef<decltype(o)>;
            if constexpr (SameAs<OT, planner::SelectOp::ColumnRef>) {
                if (!row.present[o.col_idx]) {
                    return Null{};
                }
                return move_value ? move(row.values[o.col_idx]) : row.values[o.col_idx];
            } else if constexpr (SameAs<OT, planner::SelectOp::TtlOf>) {
                const auto& meta = row.cell_meta[o.col_idx];
                if (!row.present[o.col_idx] || !meta || !io::cell_has_ttl(*meta)) {
                    return Null{};
                }
                return S32(max(S64(0), (meta->expiry_unix_ms - p.now_unix_ms) / 1000));
            } else if constexpr (SameAs<OT, planner::SelectOp::WritetimeOf>) {
                const auto& meta = row.cell_meta[o.col_idx];
                if (!row.present[o.col_idx] || !meta || !io::cell_has_writetime(*meta)) {
                    return Null{};
                }
                return meta->writetime_us;
            } else if constexpr (SameAs<OT, planner::SelectOp::Token>) {
                return key::compute_partition_token(tbl, {row.values.ptr, row.values.length});
            } else if constexpr (SameAs<OT, planner::SelectOp::FuncCall>) {
                DynamicArray<Evaluated> args;
                for (const auto& a : o.args) {
                    if (type_matches_tag<U64>(a.value)) {
                        U64 ci = get<U64>(a.value);
                        push_back(args, (ci < row.present.length && row.present[ci]) ? Evaluated{row.values[ci]} : Evaluated{Literal{Null{}}});
                    } else {
                        push_back(args, Evaluated{get<Literal>(a.value)});
                    }
                }
                EvalContext ctx = p.ctx;
                ctx.table       = &tbl;
                ctx.row_values  = row.values.ptr;
                return narrow_evaluated(call_registered_function(String8(o.name.c_str, o.name.length), {args.ptr, args.length}, ctx), o.return_type);
            } else {
                static_assert(SameAs<OT, planner::SelectOp::CountStar>, "unhandled selector");
                assert_true_always(false, "COUNT(*) is counted, not projected");
                return Null{};
            }
        });
    }

    static void project_row(const SelectPipeline& p, StoredRow& row, DynamicArray<ColumnValue>& out) {
        const auto& ops = p.plan->projection.ops;
        resize(out, ops.length);
        for (U64 i = 0; i < ops.length; i++) {
            ColumnValue value = select_value(p, ops[i], p.moves_value[i], row);
            out[i]            = type_matches_tag<Null>(value) ? move(value) : apply_conversion_stack(move(value), ops[i].conversions);
        }
    }

    static bool passes_filter(const SelectPipeline& p, const StoredRow& row) {
        if (p.plan->filter.predicates.length == 0) {
            return true;
        }
        EvalContext ctx = p.ctx;
        ctx.table       = p.table;
        ctx.row_values  = row.values.ptr;
        return evaluate_where(p.plan->filter.predicates, ctx);
    }

    // Takes one live row; false once the pipeline wants no more rows.
    static bool accept_row(SelectPipeline& p, StoredRow& row) {
        if (!passes_filter(p, row)) {
            return true;
        }
        switch (p.output) {
            case SelectOutput::Stream:
                project_row(p, row, p.projected);
                p.sink.row(p.sink.context, {p.projected.ptr, p.projected.length});
                return ++p.accepted < p.limit;
            case SelectOutput::Sorted: {
                SortedRow sorted{.clustering_key = move(row.clustering_key), .values = {}};
                project_row(p, row, sorted.values);
                push_back(p.sorted, move(sorted));
                return true;
            }
            case SelectOutput::Count:
                p.accepted++;
                return true;
        }
        return false;
    }

    // Sends what the pipeline held back to the sink; returns the number of result rows.
    static U64 finish(SelectPipeline& p) {
        switch (p.output) {
            case SelectOutput::Stream:
                return p.accepted;
            case SelectOutput::Sorted: {
                const schema::Table* tbl     = p.table;
                bool                 reverse = p.plan->locator.reverse_clustering;
                support::sort::sort<SortedRow, U64>(p.sorted, [tbl, reverse](const SortedRow& x, const SortedRow& y) {
                    Ordering ord = key::compare_clustering(
                        *tbl,
                        TArrayView<const U8, U16>(x.clustering_key.ptr, U16(x.clustering_key.length)),
                        TArrayView<const U8, U16>(y.clustering_key.ptr, U16(y.clustering_key.length))
                    );
                    return reverse ? ord == Ordering::Greater : ord == Ordering::Less;
                });
                U64 count = min(p.sorted.length, p.limit);
                for (U64 i = 0; i < count; i++) {
                    p.sink.row(p.sink.context, {p.sorted[i].values.ptr, p.sorted[i].values.length});
                }
                return count;
            }
            case SelectOutput::Count: {
                ColumnValue count = S64(p.accepted);
                p.sink.row(p.sink.context, {&count, 1});
                return 1;
            }
        }
        return 0;
    }

    // ── sources ──────────────────────────────────────────────────────────────
    // Each source reads live rows into `row` and hands them to the pipeline until it is exhausted
    // or the pipeline wants no more.

    // Reads the row `it` points at; false when it has expired.
    static coroutine::Task<bool> read_stored_row(RowIterator& it, const SelectPipeline& p, StoredRow& row) {
        if (p.output == SelectOutput::Sorted) {
            TArrayView<const U8, U16> ck = clustering_key(it);
            resize(row.clustering_key, U64(ck.length));
            os::memory_copy(row.clustering_key.ptr, ck.ptr, ck.length);
        }
        ColumnRange columns = co_await it.deref();
        if (io::row_is_expired(columns.start.metadata, p.now_unix_ms)) {
            co_return false;
        }
        if (p.read != RowRead::Nothing) {
            co_await drain_columns(p.table, columns.start, row.values, row.present, p.read == RowRead::ValuesAndCellMeta ? &row.cell_meta : nullptr);
        }
        co_return true;
    }

    // Returns false once the pipeline wants no more rows.
    static coroutine::Task<bool> scan_range(RowRange range, bool distinct, SelectPipeline& p, StoredRow& row) {
        while (range.start != range.stop) {
            bool live = co_await read_stored_row(range.start, p, row);
            if (live && !accept_row(p, row)) {
                co_return false;
            }
            if (distinct) {
                co_await range.start.advance_partition();
            } else {
                co_await range.start.advance(range.stop);
            }
        }
        co_return true;
    }

    // @note partitions are read in IN-list order, which is the order Cassandra returns them in;
    // the partition BTree is in token order. An empty IN list reads nothing.
    static coroutine::Task<void> scan_partitions(pager::ReadHandle tx, schema::Table* tbl, const planner::RowLocator& locator, bool distinct, SelectPipeline& p, StoredRow& row) {
        planner::RowLocator one = locator;
        one.pk.in_values        = {};
        one.pk.has_in           = false;
        one.pk.is_equality      = true;
        one.pk.has_begin        = true;
        one.pk.begin_inclusive  = true;
        for (const auto& pk : locator.pk.in_values) {
            one.pk.begin = pk;
            if (!co_await scan_range(co_await create_table_range_it(tx, tbl, one), distinct, p, row)) {
                co_return;
            }
        }
    }

    // Reads the row an index entry points to. The entry carries the row's pages, so this needs no
    // partition or clustering BTree lookup. False when the entry has no data or the row expired.
    static coroutine::Task<bool> read_indexed_row(pager::ReadHandle tx, const schema::Index& index, TArrayView<const U8, U16> index_key, schema::IndexEntry entry, const SelectPipeline& p, StoredRow& row) {
        if (entry.row_page == 0 && entry.static_page == 0) {
            co_return false;
        }
        // @note the key is copied out first: reading the row can evict the index page it lives on
        U16 ck_start = key::index_key_ck_start(*p.table, index, index_key);
        U16 ck_len   = max(index_key.length, ck_start) - ck_start;
        resize(row.clustering_key, U64(ck_len));
        os::memory_copy(row.clustering_key.ptr, index_key.ptr + ck_start, ck_len);

        io::RowMetadata metadata;
        auto*           cell_meta = p.read == RowRead::ValuesAndCellMeta ? &row.cell_meta : nullptr;
        co_await read_row_into(tx, p.table, entry.row_page, entry.static_page, row.values, row.present, &metadata, cell_meta, {row.clustering_key.ptr, ck_len});
        co_return !io::row_is_expired(metadata, p.now_unix_ms);
    }

    static coroutine::Task<void> scan_index(pager::ReadHandle tx, const schema::Index& index, const planner::RowLocator& locator, SelectPipeline& p, StoredRow& row) {
        auto prefix = TArrayView<const U8, U16>(locator.index_key_prefix.ptr, U16(locator.index_key_prefix.length));
        auto tree   = schema::index_btree(index, tx);
        auto it     = co_await btree::find_it<schema::IndexEntry, btree::SearchStrategy::FirstGreaterEqual>(tree, prefix);
        auto end    = btree::end<schema::IndexEntry>(tree);
        while (it != end) {
            auto key = it.key();
            if (key.length < prefix.length || os::memory_compare(key.ptr, prefix.ptr, prefix.length) != 0) {
                co_return;
            }
            bool live = co_await read_indexed_row(tx, index, key, *it, p, row);
            if (live && !accept_row(p, row)) {
                co_return;
            }
            co_await it.advance();
        }
    }

    // ── result columns ───────────────────────────────────────────────────────
    static AutoString8 selector_label(const schema::Table& tbl, const planner::SelectOp& op) {
        return visit(op.value, [&](const auto& o) -> AutoString8 {
            using OT = RemoveCVRef<decltype(o)>;
            if constexpr (SameAs<OT, planner::SelectOp::ColumnRef>) {
                return AutoString8(tbl.cols[o.col_idx].name);
            } else if constexpr (SameAs<OT, planner::SelectOp::TtlOf>) {
                return "ttl(" + AutoString8(tbl.cols[o.col_idx].name) + ")";
            } else if constexpr (SameAs<OT, planner::SelectOp::WritetimeOf>) {
                return "writetime(" + AutoString8(tbl.cols[o.col_idx].name) + ")";
            } else if constexpr (SameAs<OT, planner::SelectOp::Token>) {
                AutoString8 label{"system.token("};
                for (U64 i = 0; i < o.pk_col_indices.length; i++) {
                    label = label + (i > 0 ? ", " : "") + AutoString8(tbl.cols[o.pk_col_indices[i]].name);
                }
                return label + ")";
            } else if constexpr (SameAs<OT, planner::SelectOp::FuncCall>) {
                AutoString8 label = AutoString8(o.name) + "(";
                for (U64 i = 0; i < o.args.length; i++) {
                    String8 arg = type_matches_tag<U64>(o.args[i].value) ? tbl.cols[get<U64>(o.args[i].value)].name : String8("?");
                    label       = label + (i > 0 ? ", " : "") + AutoString8(arg);
                }
                return label + ")";
            } else {
                static_assert(SameAs<OT, planner::SelectOp::CountStar>, "unhandled selector");
                return AutoString8("count");
            }
        });
    }

    static type::Type selector_type(const schema::Table& tbl, const planner::SelectOp& op) {
        if (op.conversions.length > 0) {
            return type::create_basic(op.conversions[op.conversions.length - 1].to);
        }
        return visit(op.value, [&](const auto& o) -> type::Type {
            using OT = RemoveCVRef<decltype(o)>;
            if constexpr (SameAs<OT, planner::SelectOp::ColumnRef>) {
                return tbl.cols[o.col_idx].type;
            } else if constexpr (SameAs<OT, planner::SelectOp::TtlOf>) {
                return type::create_basic(type::Basic::int_);
            } else if constexpr (SameAs<OT, planner::SelectOp::FuncCall>) {
                return type::create_basic(o.return_type);
            } else {
                return type::create_basic(type::Basic::bigint); // writetime, token, count
            }
        });
    }

    // One column per op, labelled by its clause's alias when it has one.
    static DynamicArray<ResultColumn> result_columns(const schema::Table& tbl, const Select& stmt, const DynamicArray<planner::SelectOp>& ops) {
        DynamicArray<ResultColumn> columns;
        reserve(columns, ops.length);
        for (U64 i = 0; i < ops.length; i++) {
            bool has_alias = i < stmt.select.clauses.length && stmt.select.clauses[i].as.has_value();
            push_back(columns, ResultColumn{
                                   .name = has_alias ? AutoString8(*stmt.select.clauses[i].as) : selector_label(tbl, ops[i]),
                                   .type = selector_type(tbl, ops[i]),
                               });
        }
        return columns;
    }

    // ── system tables ────────────────────────────────────────────────────────
    // @note a projection applies only when every clause names a column; otherwise the full row is
    // returned
    static ExecutionResult select_virtual_rows(VirtualRows rows, const Select& stmt, const EvalContext& ctx, String8 keyspace, RowSink sink) {
        if (stmt.where) {
            apply_virtual_where(rows, *stmt.where, ctx);
        }

        DynamicArray<U64> kept;
        for (const auto& clause : stmt.select.clauses) {
            U64 hit = rows.columns.length;
            if (type_matches_tag<ColumnName>(clause.column.value)) {
                String8 name = get<ColumnName>(clause.column.value).identifier;
                for (U64 ci = 0; ci < rows.columns.length && hit == rows.columns.length; ci++) {
                    hit = rows.columns[ci].name == name ? ci : hit;
                }
            }
            if (hit == rows.columns.length) {
                clear(kept);
                break;
            }
            push_back(kept, hit);
        }
        if (kept.length == 0) {
            for (U64 ci = 0; ci < rows.columns.length; ci++) {
                push_back(kept, ci);
            }
        }

        DynamicArray<ResultColumn> columns;
        for (U64 ci : kept) {
            push_back(columns, ResultColumn{.name = AutoString8(rows.columns[ci].name), .type = rows.columns[ci].type});
        }
        sink.begin(sink.context, ResultSpec{
                                     .keyspace = keyspace, .table = stmt.from.table_name, .columns = {columns.ptr, columns.length}
        });

        DynamicArray<ColumnValue> values;
        resize(values, kept.length);
        for (auto& row : rows.rows) {
            for (U64 i = 0; i < kept.length; i++) {
                values[i] = move(row.values[kept[i]]);
            }
            sink.row(sink.context, {values.ptr, values.length});
        }
        return Rows{.count = rows.rows.length};
    }

    // ── statement ────────────────────────────────────────────────────────────
    static schema::Index* find_live_index(schema::Table& tbl, U64 col_idx) {
        for (auto& idx : tbl.indexes) {
            if (!idx.tombstone && idx.col_idx == col_idx) {
                return &idx;
            }
        }
        return nullptr;
    }

    coroutine::Task<ExecutionResult> execute_select(ShardStorage& shard, schema::Schema& schema, pager::ReadHandle tx, const Select& stmt, EvalContext ctx, String8 current_keyspace, RowSink sink) {
        ZoneScopedN("engine::select");
        String8 ks_name = resolve_ks_name(stmt.from.keyspace_name, current_keyspace);
        if (ks_name.length == 0) {
            co_return create_no_keyspace_specified();
        }
        if (auto system_rows = try_system_select(shard.virtual_tables, schema, ks_name, stmt.from.table_name)) {
            co_return select_virtual_rows(move(*system_rows), stmt, ctx, ks_name, sink);
        }
        // reading a system table that isn't implemented is a missing table, not a modification
        if (is_system_keyspace(ks_name)) {
            co_return create_table_not_found(ks_name, stmt.from.table_name);
        }
        auto ks = schema::read_keyspace(schema, ks_name).value;
        if (ks == nullptr) {
            co_return create_keyspace_not_found(ks_name);
        }
        auto tbl = schema::read_table(*ks, stmt.from.table_name).value;
        if (tbl == nullptr) {
            co_return create_table_not_found(ks_name, stmt.from.table_name);
        }

        if (stmt.transform && *stmt.transform == Select::Transform::JSON) {
            co_return Failure{.status = ExecutionStatus::Invalid, .message = AutoString8("SELECT JSON is not supported")};
        }
        if (stmt.group_by) {
            co_return Failure{.status = ExecutionStatus::Invalid, .message = AutoString8("GROUP BY is not supported")};
        }
        if (stmt.per_partition_limit.value) {
            co_return Failure{.status = ExecutionStatus::Invalid, .message = AutoString8("PER PARTITION LIMIT is not supported")};
        }
        U64 limit = MAX_U64;
        if (type_matches_tag<S64>(stmt.limit.value)) {
            if (get<S64>(stmt.limit.value) <= 0) {
                co_return Failure{.status = ExecutionStatus::Invalid, .message = AutoString8("LIMIT must be strictly positive")};
            }
            limit = U64(get<S64>(stmt.limit.value));
        }

        planner::SelectPlan plan = planner::plan_select(stmt, *tbl, ctx);
        if (auto err = create_error_if_plan_invalid(plan.result)) {
            co_return move(*err);
        }
        if (plan.projection.ops.length == 0) {
            for (U64 ci : tbl->select_star_col_indices) {
                push_back(plan.projection.ops, planner::SelectOp{planner::SelectOp::ColumnRef{ci}, {}});
            }
        }
        schema::Index* index = nullptr;
        if (plan.locator.index_col_idx) {
            index = find_live_index(*tbl, *plan.locator.index_col_idx);
            if (index == nullptr) {
                co_return create_server_error("secondary index not found");
            }
        }
        bool by_partition = plan.locator.pk.has_in || plan.locator.pk.in_values.length > 0;

        // @note LIMIT and ORDER BY do not apply to COUNT(*): the result is always one row
        SelectOutput output = SelectOutput::Stream;
        if (plan.projection.is_aggregate) {
            output = SelectOutput::Count;
        } else if (stmt.order_by && by_partition && index == nullptr) {
            output = SelectOutput::Sorted;
        }
        RowRead read = RowRead::Values;
        if (reads_cell_meta(plan.projection)) {
            read = RowRead::ValuesAndCellMeta;
        } else if (output == SelectOutput::Count && plan.filter.predicates.length == 0) {
            read = RowRead::Nothing;
        }

        DynamicArray<ResultColumn> columns;
        if (output == SelectOutput::Count) {
            bool has_alias = stmt.select.clauses.length > 0 && stmt.select.clauses[0].as.has_value();
            push_back(columns, ResultColumn{.name = has_alias ? AutoString8(*stmt.select.clauses[0].as) : AutoString8("count"), .type = type::create_basic(type::Basic::bigint)});
        } else {
            columns = result_columns(*tbl, stmt, plan.projection.ops);
        }
        sink.begin(sink.context, ResultSpec{
                                     .keyspace = ks_name, .table = stmt.from.table_name, .columns = {columns.ptr, columns.length}
        });

        SelectPipeline p{
            .table       = tbl,
            .plan        = &plan,
            .ctx         = ctx,
            .output      = output,
            .read        = read,
            .limit       = limit,
            .now_unix_ms = S64(os::unix_ms_now()),
            .sink        = sink,
            .moves_value = movable_ops(plan.projection.ops),
        };
        bool      distinct = static_cast<bool>(stmt.transform);
        StoredRow row;
        if (index != nullptr) {
            co_await scan_index(tx, *index, plan.locator, p, row);
        } else if (by_partition) {
            co_await scan_partitions(tx, tbl, plan.locator, distinct, p, row);
        } else {
            co_await scan_range(co_await create_table_range_it(tx, tbl, plan.locator), distinct, p, row);
        }
        co_return Rows{.count = finish(p)};
    }
}
