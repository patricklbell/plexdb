module;
#include <coroutine>
#include <cstring>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.execute.select;

import plexdb.btree;
import plexdb.btree.types;
import plexdb.os;
import plexdb.support.sort;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;
import plexdb.dynamic.containers;

import cql.column_types;
import cql.engine.storage.io;
import cql.engine.storage.column_iterator;
import cql.engine.storage.key;
import cql.engine.execute.name_resolution;
import cql.engine.execute.planner;
import cql.engine.storage.rows;
import cql.engine.execute.generated_tables;
import cql.engine.storage.clustering_compare;
import cql.engine.storage.row_store;
import cql.language.types;

using namespace cql::column_types;

namespace cql::engine {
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
        DynamicArray<ColumnValue>       values; // by table column
        DynamicArray<bool>              present;
        DynamicArray<cells::CellHeader> cells;
        DynamicArray<U8>                clustering_key; // read for sorted output only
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
                const cells::CellHeader& cell = row.cells[o.col_idx];
                if (!row.present[o.col_idx] || !cells::is_expiring(cell)) {
                    return Null{};
                }
                return S32(max(S64(0), (cell.dead_from_ms - p.now_unix_ms) / 1000));
            } else if constexpr (SameAs<OT, planner::SelectOp::WritetimeOf>) {
                const cells::CellHeader& cell = row.cells[o.col_idx];
                if (!row.present[o.col_idx] || !cells::is_written(cell)) {
                    return Null{};
                }
                return cell.ts_us;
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
        if (io::row_is_expired(columns.start.header, p.now_unix_ms)) {
            co_return false;
        }
        if (p.read != RowRead::Nothing) {
            co_await drain_columns(p.table, columns.start, row.values, row.present, p.read == RowRead::ValuesAndCellMeta ? &row.cells : nullptr);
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

        io::RowHeader header;
        auto*         cells = p.read == RowRead::ValuesAndCellMeta ? &row.cells : nullptr;
        co_await read_row_into(tx, p.table, entry.row_page, entry.static_page, row.values, row.present, &header, cells, {row.clustering_key.ptr, ck_len});
        co_return !io::row_is_expired(header, p.now_unix_ms);
    }

    static coroutine::Task<void> scan_index(pager::ReadHandle tx, schema::Table* tbl, const schema::Index& index, const planner::RowLocator& locator, SelectPipeline& p, StoredRow& row) {
        auto prefix = TArrayView<const U8, U16>(locator.index_key_prefix.ptr, U16(locator.index_key_prefix.length));
        auto tree   = schema::index_btree(index, tx);
        auto it     = co_await btree::find_it<schema::IndexEntry, btree::SearchStrategy::FirstGreaterEqual>(tree, prefix);
        auto end    = btree::end<schema::IndexEntry>(tree);
        while (it != end) {
            auto key = it.key();
            if (key.length < prefix.length || os::memory_compare(key.ptr, prefix.ptr, prefix.length) != 0) {
                co_return;
            }
            // @note a static column's entry stands for every row of its partition
            if (schema::has_clustering_keys(*p.table) && p.table->cols[index.col_idx].is_static) {
                U16                 ck_start = key::index_key_ck_start(*p.table, index, key);
                planner::RowLocator one{};
                resize(one.pk.begin, U64(ck_start - prefix.length));
                os::memory_copy(one.pk.begin.ptr, key.ptr + prefix.length, ck_start - prefix.length);
                one.pk.has_begin       = true;
                one.pk.begin_inclusive = true;
                one.pk.is_equality     = true;
                co_await it.advance();
                if (!co_await scan_range(co_await create_table_range_it(tx, tbl, one), false, p, row)) {
                    co_return;
                }
                continue;
            }
            bool live = co_await read_indexed_row(tx, index, key, *it, p, row);
            if (live && !accept_row(p, row)) {
                co_return;
            }
            co_await it.advance();
        }
    }

    // Whether `key` lies within `bounds`; a partial bound compares equal to every key it starts.
    static bool within(const planner::KeyBounds& bounds, TArrayView<const U8, U16> key, const clustering_compare::ClusteringKeyComparator& compare) {
        auto view = [](const DynamicArray<U8>& bytes) {
            return TArrayView<const U8, U16>(bytes.ptr, U16(bytes.length));
        };
        if (bounds.has_in || bounds.in_values.length > 0) {
            for (const auto& value : bounds.in_values) {
                if (compare(key, view(value)) == Ordering::Equal) {
                    return true;
                }
            }
            return false;
        }
        if (bounds.has_begin) {
            Ordering o = compare(key, view(bounds.begin));
            if (o == Ordering::Less || (o == Ordering::Equal && !bounds.begin_inclusive && !bounds.is_equality)) {
                return false;
            }
        }
        if (bounds.has_end) {
            Ordering o = compare(key, view(bounds.end));
            if (o == Ordering::Greater || (o == Ordering::Equal && !bounds.end_inclusive)) {
                return false;
            }
        }
        return !bounds.is_equality || !bounds.has_begin || compare(key, view(bounds.begin)) == Ordering::Equal;
    }

    // Feeds a generated table's rows to the pipeline in the order a stored table's are read:
    // partitions in token order, rows in clustering order.
    static void scan_generated(DynamicArray<row_store::Row> rows, const planner::RowLocator& locator, bool distinct, SelectPipeline& p, StoredRow& row) {
        const schema::Table& tbl = *p.table;
        struct Keyed {
            DynamicArray<U8> partition;
            DynamicArray<U8> clustering;
            U64              index;
        };
        DynamicArray<Keyed> keyed;
        reserve(keyed, rows.length);
        for (U64 i = 0; i < rows.length; i++) {
            DynamicArray<Evaluated> clustering;
            for (U64 ci : tbl.clustering_key_col_indices) {
                push_back(clustering, Evaluated{rows[i][ci]});
            }
            push_back(keyed, Keyed{
                                 .partition  = key::encode_partition_key(tbl, {rows[i].ptr, rows[i].length}),
                                 .clustering = key::encode_clustering_prefix(tbl, {clustering.ptr, clustering.length}),
                                 .index      = i,
                             });
        }
        clustering_compare::ClusteringKeyComparator partition_compare{
            {tbl.partition_key_specs.ptr, tbl.partition_key_specs.length}
        };
        clustering_compare::ClusteringKeyComparator clustering_compare{
            {tbl.clustering_key_specs.ptr, tbl.clustering_key_specs.length}
        };
        auto view = [](const DynamicArray<U8>& bytes) {
            return TArrayView<const U8, U16>(bytes.ptr, U16(bytes.length));
        };
        bool reverse = locator.reverse_clustering;
        support::sort::sort<Keyed, U64>(keyed, [&](const Keyed& a, const Keyed& b) {
            Ordering o = partition_compare(view(a.partition), view(b.partition));
            if (o != Ordering::Equal) {
                return o == Ordering::Less;
            }
            o = clustering_compare(view(a.clustering), view(b.clustering));
            return reverse ? o == Ordering::Greater : o == Ordering::Less;
        });

        const DynamicArray<U8>* last_partition = nullptr;
        for (const Keyed& k : keyed) {
            if (!within(locator.pk, view(k.partition), partition_compare) || !within(locator.ck, view(k.clustering), clustering_compare)) {
                continue;
            }
            if (distinct && last_partition != nullptr && partition_compare(view(*last_partition), view(k.partition)) == Ordering::Equal) {
                continue;
            }
            last_partition = &k.partition;
            row.values     = move(rows[k.index]);
            resize(row.present, row.values.length);
            for (U64 ci = 0; ci < row.values.length; ci++) {
                row.present[ci] = !type_matches_tag<Null>(row.values[ci]);
            }
            clear(row.cells);
            resize(row.cells, row.values.length);
            row.clustering_key = k.clustering;
            if (!accept_row(p, row)) {
                return;
            }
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

    // ── statement ────────────────────────────────────────────────────────────
    static const schema::Index* find_index(const schema::Table& tbl, U64 col_idx) {
        for (const auto& idx : tbl.indexes) {
            if (idx.col_idx == col_idx) {
                return &idx;
            }
        }
        return nullptr;
    }

    coroutine::Task<ExecutionResult> execute_select(const LocalNode& node, const schema::Schema& schema, pager::ReadHandle tx, const Select& stmt, EvalContext ctx, String8 current_keyspace, RowSink sink) {
        ZoneScopedN("engine::select");
        ResolvedTable resolved = resolve_table(schema, stmt.from, current_keyspace, Access::Read);
        if (resolved.failure) {
            co_return move(*resolved.failure);
        }
        String8        ks_name = resolved.keyspace_name;
        schema::Table* tbl     = resolved.table;

        if (stmt.transform && *stmt.transform == Select::Transform::JSON) {
            co_return Failure{.kind = FailureKind::Invalid, .message = AutoString8("SELECT JSON is not supported")};
        }
        if (stmt.group_by) {
            co_return Failure{.kind = FailureKind::Invalid, .message = AutoString8("GROUP BY is not supported")};
        }
        if (stmt.per_partition_limit.value) {
            co_return Failure{.kind = FailureKind::Invalid, .message = AutoString8("PER PARTITION LIMIT is not supported")};
        }
        U64 limit = MAX_U64;
        if (type_matches_tag<S64>(stmt.limit.value)) {
            if (get<S64>(stmt.limit.value) <= 0) {
                co_return Failure{.kind = FailureKind::Invalid, .message = AutoString8("LIMIT must be strictly positive")};
            }
            limit = U64(get<S64>(stmt.limit.value));
        }

        planner::SelectPlan plan = planner::plan_select(stmt, *tbl, ctx);
        if (auto err = planner::plan_failure(plan.result)) {
            co_return move(*err);
        }
        if (plan.projection.ops.length == 0) {
            for (U64 ci : tbl->select_star_col_indices) {
                push_back(plan.projection.ops, planner::SelectOp{planner::SelectOp::ColumnRef{ci}, {}});
            }
        }
        const schema::Index* index = nullptr;
        if (plan.locator.index_col_idx) {
            index = find_index(*tbl, *plan.locator.index_col_idx);
            if (index == nullptr) {
                co_return server_error("secondary index not found");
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
        if (tbl->generated) {
            scan_generated(generate_rows(node, schema, *tbl), plan.locator, distinct, p, row);
        } else if (index != nullptr) {
            co_await scan_index(tx, tbl, *index, plan.locator, p, row);
        } else if (by_partition) {
            co_await scan_partitions(tx, tbl, plan.locator, distinct, p, row);
        } else {
            co_await scan_range(co_await create_table_range_it(tx, tbl, plan.locator), distinct, p, row);
        }
        co_return Rows{.count = finish(p)};
    }
}
