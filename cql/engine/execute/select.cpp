module;
#include <coroutine>
#include <cstring>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.execute.select;

import plexdb.btree;
import plexdb.btree.types;
import plexdb.os;
import plexdb.sort;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;
import plexdb.dynamic.containers;

import cql.column_types;
import cql.engine.storage.io;
import cql.engine.storage.column_iterator;
import cql.engine.storage.key;
import cql.engine.storage.locator;
import cql.engine.execute.name_resolution;
import cql.engine.plan.select_plan;
import cql.engine.execute.arithmetic;
import cql.engine.execute.functions;
import cql.engine.execute.json;
import cql.engine.execute.paging;
import cql.language.column_value;
import cql.engine.storage.rows;
import cql.engine.execute.generated_tables;
import cql.engine.storage.clustering_compare;
import cql.engine.storage.row_store;
import cql.language.types;

using namespace cql::column_types;

namespace cql::engine {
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
        Stream,    // each row goes to the sink as it is read
        Sorted,    // PK IN with ORDER BY: partitions are read in IN order, so rows are sorted first
        Aggregate, // aggregates or GROUP BY: one row per group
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
        U64                       in_position; // its partition's position in the IN list
        DynamicArray<ColumnValue> values;
    };

    // the rows a group has read: its aggregates, and its first row, which the selection's
    // non-aggregated columns come from
    struct Group {
        bool                                    open = false;
        StoredRow                               first;
        DynamicArray<ColumnValue>               key; // its GROUP BY columns' values
        DynamicArray<functions::AggregateState> states;
    };

    struct SelectPipeline {
        const schema::Table*       table;
        const planner::SelectPlan* plan;
        EvalContext                ctx;
        SelectOutput               output;
        RowRead                    read;
        U64                        limit; // rows (or groups) this page may still return under LIMIT
        U64                        per_partition_limit;
        U64                        page_size;
        S64                        now_unix_ms;
        RowSink                    sink;
        DynamicArray<bool>         moves_value; // per output; see `movable_outputs`
        U64                        accepted        = 0;
        Optional<Failure>          error           = {};
        DynamicArray<ColumnValue>  projected       = {};
        DynamicArray<SortedRow>    sorted          = {};
        Group                      group           = {};
        DynamicArray<ColumnValue>  partition       = {}; // the partition key of the last row (or group) counted
        U64                        partition_count = 0;
        U64                        in_position     = 0; // the IN-list position of the partition being read
        // set when the page is full and rows may remain; `resume` is then where the next page starts
        bool       page_full = false;
        PageCursor resume    = {};
    };

    static bool reads_cell_meta(const planner::ProjectionPlan& projection) {
        for (const auto& node : projection.nodes) {
            if (type_matches_tag<planner::SelectNode::CellMeta>(node.value)) {
                return true;
            }
        }
        return false;
    }

    // @profile an output that is only a column moves its value out of the stored row, instead of
    // copying it, when no other node reads that column
    static DynamicArray<bool> movable_outputs(const planner::ProjectionPlan& projection) {
        DynamicArray<bool> moves;
        resize(moves, projection.outputs.length);
        for (U64 i = 0; i < projection.outputs.length; i++) {
            const auto& node = projection.nodes[projection.outputs[i]];
            if (!type_matches_tag<planner::SelectNode::Column>(node.value)) {
                continue;
            }
            U64 col     = get<planner::SelectNode::Column>(node.value).col_idx;
            U64 readers = 0;
            for (const auto& other : projection.nodes) {
                readers += type_matches_tag<planner::SelectNode::Column>(other.value) && get<planner::SelectNode::Column>(other.value).col_idx == col;
                readers += type_matches_tag<planner::SelectNode::CellMeta>(other.value) && get<planner::SelectNode::CellMeta>(other.value).col_idx == col;
            }
            U64 outputs = 0;
            for (U32 out : projection.outputs) {
                outputs += out == projection.outputs[i];
            }
            moves[i] = readers == 1 && outputs == 1;
        }
        return moves;
    }

    static ColumnValue element_of(
        const ColumnValue& collection, const type::Type& collection_type, const planner::SelectNode::Element& e,
        const ColumnValue* from, const ColumnValue* to
    ) {
        bool              is_map   = type_matches_tag<type::Map>(collection_type.value);
        const type::Type& key_type = is_map ? get<type::Map>(collection_type.value).key : get<type::Set>(collection_type.value).key;
        auto              in_range = [&](const ColumnValue& key) {
            return (from == nullptr || type_matches_tag<Null>(*from) || compare_typed_values(key, *from, key_type) >= 0) && (to == nullptr || type_matches_tag<Null>(*to) || compare_typed_values(key, *to, key_type) <= 0);
        };
        if (is_map) {
            const auto& map = get<DynamicMap<NestedColumnValue, NestedColumnValue>>(collection);
            if (!e.slice) {
                for (const auto* entry : sorted_map_entries(map, key_type)) {
                    if (compare_typed_values(entry->first.value, *from, key_type) == 0) {
                        return entry->second.value;
                    }
                }
                return Null{};
            }
            DynamicMap<NestedColumnValue, NestedColumnValue> out{};
            for (const auto* entry : sorted_map_entries(map, key_type)) {
                if (in_range(entry->first.value)) {
                    insert(out, entry->first, entry->second);
                }
            }
            return length(out) == 0 ? ColumnValue{Null{}} : ColumnValue{move(out)};
        }
        const auto& set = get<DynamicSet<NestedColumnValue>>(collection);
        if (!e.slice) {
            for (const auto* element : sorted_set_elements(set, key_type)) {
                if (compare_typed_values(element->value, *from, key_type) == 0) {
                    return element->value;
                }
            }
            return Null{};
        }
        DynamicSet<NestedColumnValue> out{};
        for (const auto* element : sorted_set_elements(set, key_type)) {
            if (in_range(element->value)) {
                insert(out, *element);
            }
        }
        return length(out) == 0 ? ColumnValue{Null{}} : ColumnValue{move(out)};
    }

    // the value of node `index` for `row`; an aggregate gives the group's result
    static Failure arithmetic_failure(const planner::SelectNode::Arithmetic& n, const AutoString8& reason) {
        AutoString8 lhs(plexdb::to_str(n.lhs_type));
        AutoString8 rhs(plexdb::to_str(n.rhs_type));
        Failure     failure{
                .kind     = FailureKind::FunctionFailure,
                .message  = "the operation '"_as + lhs + " " + operator_text(n.op) + " " + rhs + "' failed: " + reason,
                .keyspace = "system"_as,
                .table    = {},
                .function = AutoString8(arithmetic::function_name(n.op)),
        };
        push_back(failure.argument_types, move(lhs));
        push_back(failure.argument_types, move(rhs));
        return failure;
    }

    static ColumnValue evaluate_node(SelectPipeline& p, U32 index, const StoredRow& row) {
        const planner::SelectNode& node = p.plan->projection.nodes[index];
        return visit(node.value, [&](const auto& n) -> ColumnValue {
            using NT = RemoveCVRef<decltype(n)>;
            if constexpr (SameAs<NT, planner::SelectNode::Column>) {
                return row.present.length > n.col_idx && row.present[n.col_idx] ? row.values[n.col_idx] : ColumnValue{Null{}};
            } else if constexpr (SameAs<NT, planner::SelectNode::Constant>) {
                return n.value;
            } else if constexpr (SameAs<NT, planner::SelectNode::CellMeta>) {
                if (row.present.length <= n.col_idx || !row.present[n.col_idx]) {
                    return Null{};
                }
                const cells::CellHeader& cell = row.cells[n.col_idx];
                if (n.meta == planner::SelectNode::Meta::Ttl) {
                    return cells::is_expiring(cell) ? ColumnValue{S32(max(S64(0), (cell.dead_from_ms - p.now_unix_ms) / 1000))} : ColumnValue{Null{}};
                }
                return cells::is_written(cell) ? ColumnValue{cell.ts_us} : ColumnValue{Null{}};
            } else if constexpr (SameAs<NT, planner::SelectNode::Call>) {
                DynamicArray<ColumnValue> args;
                for (U32 a : n.args) {
                    push_back(args, evaluate_node(p, a, row));
                }
                functions::CallResult result = functions::call(n.function, {
                                                                               args.ptr, args.length
                },
                                                               functions::CallContext{.parameters = {n.parameters.ptr, n.parameters.length}, .table = p.table});
                if (!result && !p.error) {
                    p.error = invalid(move(result.error()));
                }
                return result ? move(*result) : ColumnValue{Null{}};
            } else if constexpr (SameAs<NT, planner::SelectNode::AggregateCall>) {
                return functions::aggregate_result(n.kind, node.type, p.group.states[n.slot]);
            } else if constexpr (SameAs<NT, planner::SelectNode::Field>) {
                ColumnValue base = evaluate_node(p, n.base, row);
                if (!type_matches_tag<DynamicArray<NestedColumnValue>>(base)) {
                    return Null{};
                }
                const auto& fields = get<DynamicArray<NestedColumnValue>>(base);
                return n.field < fields.length ? fields[n.field].value : ColumnValue{Null{}};
            } else if constexpr (SameAs<NT, planner::SelectNode::Element>) {
                ColumnValue base = evaluate_node(p, n.base, row);
                if (type_matches_tag<Null>(base)) {
                    return Null{};
                }
                ColumnValue from = n.from ? evaluate_node(p, *n.from, row) : ColumnValue{Null{}};
                ColumnValue to   = n.to ? evaluate_node(p, *n.to, row) : ColumnValue{Null{}};
                if (!n.slice && type_matches_tag<Null>(from)) {
                    return Null{};
                }
                return element_of(base, p.plan->projection.nodes[n.base].type, n, n.from ? &from : nullptr, n.to ? &to : nullptr);
            } else if constexpr (SameAs<NT, planner::SelectNode::Tuple>) {
                DynamicArray<NestedColumnValue> elements;
                for (U32 element : n.elements) {
                    push_back(elements, NestedColumnValue{evaluate_node(p, element, row)});
                }
                return ColumnValue{move(elements)};
            } else if constexpr (SameAs<NT, planner::SelectNode::Negation>) {
                return arithmetic::negate({.value = evaluate_node(p, n.operand, row), .type = n.operand_type});
            } else if constexpr (SameAs<NT, planner::SelectNode::Arithmetic>) {
                auto result = arithmetic::calculate(
                    n.op, {.value = evaluate_node(p, n.lhs, row), .type = n.lhs_type}, {.value = evaluate_node(p, n.rhs, row), .type = n.rhs_type}
                );
                if (!result && !p.error) {
                    p.error = arithmetic_failure(n, result.error());
                }
                return result ? move(*result) : ColumnValue{Null{}};
            } else {
                static_assert(SameAs<NT, planner::SelectNode::Cast>, "unhandled selection node");
                return functions::cast_value(evaluate_node(p, n.base, row), n.from, n.to);
            }
        });
    }

    static void project_row(SelectPipeline& p, StoredRow& row, DynamicArray<ColumnValue>& out) {
        const auto& outputs = p.plan->projection.outputs;
        resize(out, outputs.length);
        for (U64 i = 0; i < outputs.length; i++) {
            const auto& node = p.plan->projection.nodes[outputs[i]];
            if (p.moves_value[i]) {
                U64 col = get<planner::SelectNode::Column>(node.value).col_idx;
                out[i]  = row.present[col] ? move(row.values[col]) : ColumnValue{Null{}};
            } else {
                out[i] = evaluate_node(p, outputs[i], row);
            }
        }
    }

    static bool passes_filter(const SelectPipeline& p, const StoredRow& row) {
        if (p.plan->predicates.length == 0) {
            return true;
        }
        EvalContext ctx = p.ctx;
        ctx.table       = p.table;
        ctx.row_values  = row.values.ptr;
        return evaluate_where(p.plan->predicates, ctx);
    }

    static bool same_values(
        const SelectPipeline& p, const DynamicArray<ColumnValue>& a, const StoredRow& row, const DynamicArray<U64>& cols
    ) {
        if (a.length != cols.length) {
            return false;
        }
        for (U64 i = 0; i < cols.length; i++) {
            const ColumnValue& v = row.present[cols[i]] ? row.values[cols[i]] : ColumnValue{Null{}};
            if (compare_typed_values(a[i], v, p.table->cols[cols[i]].type) != 0) {
                return false;
            }
        }
        return true;
    }

    static void copy_values(DynamicArray<ColumnValue>& out, const StoredRow& row, const DynamicArray<U64>& cols) {
        resize(out, cols.length);
        for (U64 i = 0; i < cols.length; i++) {
            out[i] = row.present[cols[i]] ? row.values[cols[i]] : ColumnValue{Null{}};
        }
    }

    // counts a returned row (or group); false once the pipeline wants no more
    static bool count_returned(SelectPipeline& p) {
        p.accepted++;
        p.page_full = p.accepted >= p.page_size && p.accepted < p.limit;
        return p.accepted < p.limit && !p.page_full;
    }

    // counts a row (or group) against PER PARTITION LIMIT; false when its partition is full
    static bool within_partition_limit(SelectPipeline& p, const StoredRow& row) {
        if (p.per_partition_limit == MAX_U64) {
            return true;
        }
        const auto& pk = p.table->partition_key_col_indices;
        if (p.partition_count == 0 || !same_values(p, p.partition, row, pk)) {
            copy_values(p.partition, row, pk);
            p.partition_count = 0;
        }
        return ++p.partition_count <= p.per_partition_limit;
    }

    static void reset_group(SelectPipeline& p) {
        clear(p.group.states);
        resize(p.group.states, U64(p.plan->projection.aggregate_slots));
    }

    // sends the open group's row; false once the pipeline wants no more rows
    static bool emit_group(SelectPipeline& p) {
        if (!within_partition_limit(p, p.group.first)) {
            return true;
        }
        project_row(p, p.group.first, p.projected);
        p.sink.row(p.sink.context, {p.projected.ptr, p.projected.length});
        return count_returned(p);
    }

    static void aggregate_row(SelectPipeline& p, const StoredRow& row) {
        for (const auto& node : p.plan->projection.nodes) {
            if (!type_matches_tag<planner::SelectNode::AggregateCall>(node.value)) {
                continue;
            }
            const auto& call = get<planner::SelectNode::AggregateCall>(node.value);
            ColumnValue arg  = call.arg ? evaluate_node(p, *call.arg, row) : ColumnValue{Null{}};
            functions::aggregate_add(
                call.kind, call.arg ? p.plan->projection.nodes[*call.arg].type : node.type, p.group.states[call.slot],
                arg
            );
        }
    }

    // Takes one live row; false once the pipeline wants no more rows.
    static bool accept_row(SelectPipeline& p, StoredRow& row) {
        if (!passes_filter(p, row)) {
            return true;
        }
        switch (p.output) {
            case SelectOutput::Stream:
                if (!within_partition_limit(p, row)) {
                    return true;
                }
                project_row(p, row, p.projected);
                p.sink.row(p.sink.context, {p.projected.ptr, p.projected.length});
                return !p.error && count_returned(p);
            case SelectOutput::Sorted: {
                if (!within_partition_limit(p, row)) {
                    return true;
                }
                SortedRow sorted{.clustering_key = move(row.clustering_key), .in_position = p.in_position, .values = {}};
                project_row(p, row, sorted.values);
                push_back(p.sorted, move(sorted));
                return !p.error;
            }
            case SelectOutput::Aggregate: {
                const auto& group_by = p.plan->group_by;
                if (p.group.open && group_by.length > 0 && !same_values(p, p.group.key, row, group_by)) {
                    if (!emit_group(p)) {
                        // `row` opens the next group and is not yet counted
                        p.group.open       = false;
                        p.resume.inclusive = true;
                        return false;
                    }
                    p.group.open = false;
                }
                if (!p.group.open) {
                    reset_group(p);
                    p.group.first.values  = row.values;
                    p.group.first.present = row.present;
                    p.group.first.cells   = row.cells;
                    p.group.open          = true;
                    copy_values(p.group.key, row, group_by);
                }
                aggregate_row(p, row);
                return !p.error;
            }
        }
        return false;
    }

    // the order of sorted output: by clustering key, then by the IN-list position of the
    // partition, so that every page sorts the rows the same way
    static Ordering compare_sorted(
        const SelectPipeline& p, const DynamicArray<U8>& x_ck, U64 x_in, const DynamicArray<U8>& y_ck, U64 y_in
    ) {
        bool     reverse = p.plan->locator.reverse_clustering;
        Ordering ord     = Ordering::Equal;
        // a partition's static row alone has no clustering key, which orders first
        if (x_ck.length == 0 && y_ck.length == 0) {
            ord = Ordering::Equal;
        } else if (x_ck.length == 0 || y_ck.length == 0) {
            ord = x_ck.length < y_ck.length ? Ordering::Less : Ordering::Greater;
        } else {
            ord = key::compare_clustering(*p.table, x_ck, y_ck);
        }
        if (reverse) {
            ord = opposite(ord);
        }
        if (ord != Ordering::Equal || x_in == y_in) {
            return ord;
        }
        return x_in < y_in ? Ordering::Less : Ordering::Greater;
    }

    // sends what the pipeline held back to the sink; returns the number of result rows on this page.
    // `sorted_resume` is where sorted output resumes
    static U64 finish(SelectPipeline& p, const PageCursor* sorted_resume) {
        switch (p.output) {
            case SelectOutput::Stream:
                return p.accepted;
            case SelectOutput::Sorted: {
                sort::sort<SortedRow, U64>(p.sorted, [&p](const SortedRow& x, const SortedRow& y) {
                    return compare_sorted(p, x.clustering_key, x.in_position, y.clustering_key, y.in_position) == Ordering::Less;
                });
                U64 first = 0;
                if (sorted_resume) {
                    while (first < p.sorted.length && compare_sorted(p, p.sorted[first].clustering_key, p.sorted[first].in_position, sorted_resume->clustering, sorted_resume->in_position) != Ordering::Greater) {
                        first++;
                    }
                }
                U64 count = min(min(p.sorted.length - first, p.limit), p.page_size);
                for (U64 i = first; i < first + count; i++) {
                    p.sink.row(p.sink.context, {p.sorted[i].values.ptr, p.sorted[i].values.length});
                }
                p.page_full = first + count < p.sorted.length && count < p.limit;
                if (p.page_full) {
                    const SortedRow& last = p.sorted[first + count - 1];
                    p.resume              = PageCursor{.source = PageCursor::Source::Sorted, .inclusive = false, .partition = {}, .clustering = last.clustering_key, .index_key = {}, .in_position = last.in_position};
                }
                return count;
            }
            case SelectOutput::Aggregate:
                if (p.group.open) {
                    emit_group(p);
                    // the source is exhausted, so this group is the last
                    p.page_full = false;
                } else if (p.plan->group_by.length == 0 && p.accepted == 0) {
                    reset_group(p);
                    clear(p.group.first.present);
                    project_row(p, p.group.first, p.projected);
                    p.sink.row(p.sink.context, {p.projected.ptr, p.projected.length});
                    p.accepted++;
                }
                return p.accepted;
        }
        return 0;
    }

    // ========================================================================
    // sources
    // ========================================================================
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

    static DynamicArray<U8> copy_bytes(TArrayView<const U8, U16> bytes) {
        DynamicArray<U8> out;
        resize(out, U64(bytes.length));
        os::memory_copy(out.ptr, bytes.ptr, bytes.length);
        return out;
    }

    // false once the pipeline wants no more rows, `p.resume` is then the next row if the page is full
    // @note a partition with an empty clustering range yields a row only with `static_only_rows`
    static coroutine::Task<bool> scan_range(
        RowRange range, bool distinct, SelectPipeline& p, StoredRow& row, bool static_only_rows = true
    ) {
        while (range.start != range.stop) {
            if (!static_only_rows && range.start.static_only_row) {
                co_await range.start.advance(range.stop);
                continue;
            }
            bool live = co_await read_stored_row(range.start, p, row);
            if (live && !accept_row(p, row)) {
                if (p.page_full) {
                    p.resume.source     = PageCursor::Source::Rows;
                    p.resume.partition  = copy_bytes(range.start.partition_it.key());
                    p.resume.clustering = copy_bytes(clustering_key(range.start));
                }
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

    // clustering bounds from `cursor` on, within `ck`
    // @note a cursor always holds a full clustering key
    static KeyBounds clustering_from(const KeyBounds& ck, const PageCursor& cursor, bool reverse) {
        KeyBounds out = ck;
        if (cursor.clustering.length == 0 || ck.is_equality) {
            return out;
        }
        if (reverse) {
            out.has_end        = true;
            out.end            = cursor.clustering;
            out.end_inclusive  = cursor.inclusive;
            out.end_is_partial = false;
        } else {
            out.has_begin        = true;
            out.begin            = cursor.clustering;
            out.begin_inclusive  = cursor.inclusive;
            out.begin_is_partial = false;
        }
        return out;
    }

    // whether rows of the cursor's partition remain to be read
    static bool partition_continues(const KeyBounds& ck, const PageCursor& cursor, bool distinct) {
        return cursor.inclusive || (!distinct && cursor.clustering.length > 0 && !ck.is_equality);
    }

    // the locator of the single partition `partition_key` within `locator`
    static RowLocator one_partition(const RowLocator& locator, const DynamicArray<U8>& partition_key) {
        RowLocator one         = locator;
        one.pk                 = {};
        one.pk.begin           = partition_key;
        one.pk.has_begin       = true;
        one.pk.begin_inclusive = true;
        one.pk.is_equality     = true;
        return one;
    }

    // scans the rows `locator` selects, from `cursor` on when there is one. Returns false once the
    // pipeline wants no more rows
    static coroutine::Task<bool> scan_table(
        pager::ReadHandle tx, schema::Table* tbl, const RowLocator& locator, bool distinct, const PageCursor* cursor,
        SelectPipeline& p, StoredRow& row
    ) {
        if (cursor == nullptr) {
            co_return co_await scan_range(co_await create_table_range_it(tx, tbl, locator), distinct, p, row);
        }
        if (partition_continues(locator.ck, *cursor, distinct)) {
            RowLocator rest_of_partition = one_partition(locator, cursor->partition);
            rest_of_partition.ck         = clustering_from(locator.ck, *cursor, locator.reverse_clustering);
            // the partition's rows were read up to the cursor, so it is not a static-only row,
            // unless the cursor is that row
            bool at_static_only_row = cursor->inclusive && cursor->clustering.length == 0;
            if (!co_await scan_range(co_await create_table_range_it(tx, tbl, rest_of_partition), distinct, p, row, at_static_only_row)) {
                co_return false;
            }
        }
        if (locator.pk.is_equality) {
            co_return true;
        }
        RowLocator later_partitions         = locator;
        later_partitions.pk.begin           = cursor->partition;
        later_partitions.pk.has_begin       = true;
        later_partitions.pk.begin_inclusive = false;
        co_return co_await scan_range(co_await create_table_range_it(tx, tbl, later_partitions), distinct, p, row);
    }

    // @note partitions are read in IN-list order, which is the order Cassandra returns them in;
    // the partition BTree is in token order. An empty IN list reads nothing.
    // `cursor`, when there is one, names a partition of the IN list
    static coroutine::Task<void> scan_partitions(
        pager::ReadHandle tx, schema::Table* tbl, const RowLocator& locator, bool distinct, const PageCursor* cursor,
        SelectPipeline& p, StoredRow& row
    ) {
        U64 first = 0;
        while (cursor != nullptr && first < locator.pk.in_values.length && locator.pk.in_values[first] != cursor->partition) {
            first++;
        }
        for (U64 i = first; i < locator.pk.in_values.length; i++) {
            p.in_position = i;
            if (!co_await scan_table(tx, tbl, one_partition(locator, locator.pk.in_values[i]), distinct, i == first ? cursor : nullptr, p, row)) {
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

    // `cursor`, when there is one, names an entry of the index, and for a static column's entry a
    // row of its partition
    static coroutine::Task<void> scan_index(
        pager::ReadHandle tx, schema::Table* tbl, const schema::Index& index, const RowLocator& locator,
        const PageCursor* cursor, SelectPipeline& p, StoredRow& row
    ) {
        auto prefix = locator.index_key_prefix;
        auto from   = cursor != nullptr ? cursor->index_key : prefix;
        auto tree   = schema::index_btree(index, tx);
        auto it     = co_await btree::find_it<schema::IndexEntry, btree::SearchStrategy::FirstGreaterEqual>(tree, from);
        auto end    = btree::end<schema::IndexEntry>(tree);
        while (it != end) {
            auto key = it.key();
            if (key.length < prefix.length || os::memory_compare(key.ptr, prefix.ptr, prefix.length) != 0) {
                co_return;
            }
            // @note the key is copied before reading rows, which can evict the index page it lives on
            DynamicArray<U8>  entry_key = copy_bytes(key);
            const PageCursor* resumed   = cursor != nullptr && entry_key == cursor->index_key ? cursor : nullptr;
            // @note a static column's entry stands for every row of its partition
            if (schema::has_clustering_keys(*p.table) && p.table->cols[index.col_idx].is_static) {
                U16              ck_start = key::index_key_ck_start(*p.table, index, key);
                DynamicArray<U8> partition_key;
                resize(partition_key, U64(ck_start - prefix.length));
                os::memory_copy(partition_key.ptr, key.ptr + prefix.length, ck_start - prefix.length);
                co_await it.advance();
                if (!co_await scan_table(tx, tbl, one_partition(RowLocator{}, partition_key), false, resumed, p, row)) {
                    if (p.page_full) {
                        p.resume.source    = PageCursor::Source::Index;
                        p.resume.index_key = move(entry_key);
                    }
                    co_return;
                }
                continue;
            }
            if (resumed != nullptr && !resumed->inclusive) {
                co_await it.advance();
                continue;
            }
            bool live = co_await read_indexed_row(tx, index, key, *it, p, row);
            if (live && !accept_row(p, row)) {
                if (p.page_full) {
                    p.resume.source    = PageCursor::Source::Index;
                    p.resume.index_key = move(entry_key);
                }
                co_return;
            }
            co_await it.advance();
        }
    }

    // Whether `key` lies within `bounds`; a partial bound compares equal to every key it starts.
    static bool within(const KeyBounds& bounds, TArrayView<const U8, U16> key, const clustering_compare::ClusteringKeyComparator& compare) {
        auto view = [](const DynamicArray<U8>& bytes) {
            return bytes;
        };
        if (bounds.has_in) {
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
    static void scan_generated(
        DynamicArray<row_store::Row> rows, const RowLocator& locator, bool distinct, const PageCursor* cursor,
        SelectPipeline& p, StoredRow& row
    ) {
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
            return bytes;
        };
        bool reverse = locator.reverse_clustering;
        sort::sort<Keyed, U64>(keyed, [&](const Keyed& a, const Keyed& b) {
            Ordering o = partition_compare(view(a.partition), view(b.partition));
            if (o != Ordering::Equal) {
                return o == Ordering::Less;
            }
            o = clustering_compare(view(a.clustering), view(b.clustering));
            return reverse ? o == Ordering::Greater : o == Ordering::Less;
        });

        // the order rows are read in; the cursor's row compares equal to itself
        auto read_order = [&](const Keyed& k, const PageCursor& c) {
            Ordering o = partition_compare(view(k.partition), view(c.partition));
            if (o != Ordering::Equal) {
                return o;
            }
            o = clustering_compare(view(k.clustering), view(c.clustering));
            return reverse ? opposite(o) : o;
        };

        const DynamicArray<U8>* last_partition = nullptr;
        for (const Keyed& k : keyed) {
            if (!within(locator.pk, view(k.partition), partition_compare) || !within(locator.ck, view(k.clustering), clustering_compare)) {
                continue;
            }
            if (cursor != nullptr) {
                Ordering o = read_order(k, *cursor);
                if (o == Ordering::Less || (o == Ordering::Equal && !cursor->inclusive)) {
                    continue;
                }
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
                if (p.page_full) {
                    p.resume.source     = PageCursor::Source::Rows;
                    p.resume.partition  = k.partition;
                    p.resume.clustering = k.clustering;
                }
                return;
            }
        }
    }

    // ========================================================================
    // result columns
    // ========================================================================
    // one column per output, labelled by its clause's alias when it has one
    static DynamicArray<ResultColumn> result_columns(const Select& stmt, const planner::ProjectionPlan& projection) {
        DynamicArray<ResultColumn> columns;
        reserve(columns, projection.outputs.length);
        for (U64 i = 0; i < projection.outputs.length; i++) {
            bool has_alias = i < stmt.select.clauses.length && stmt.select.clauses[i].as.has_value();
            push_back(columns, ResultColumn{
                                   .name = has_alias ? AutoString8(*stmt.select.clauses[i].as) : projection.labels[i],
                                   .type = projection.nodes[projection.outputs[i]].type,
                               });
        }
        return columns;
    }

    // ========================================================================
    // statement
    // ========================================================================
    static const schema::Index* find_index(const schema::Table& tbl, U64 col_idx, schema::IndexKind kind) {
        for (const auto& idx : tbl.indexes) {
            if (idx.col_idx == col_idx && idx.kind == kind) {
                return &idx;
            }
        }
        return nullptr;
    }

    // SELECT JSON: each row as one text column, an object keyed by the selection's names
    struct JsonRows {
        RowSink                    inner;
        DynamicArray<ResultColumn> columns{};
        ResultColumn               json_column{.name = "[json]"_as, .type = type::create_basic(type::Basic::text)};
    };

    static void json_warn(void* context, String8 message) {
        RowSink inner = static_cast<JsonRows*>(context)->inner;
        inner.warn(inner.context, message);
    }

    static void json_begin(void* context, const ResultSpec& spec) {
        JsonRows& rows = *static_cast<JsonRows*>(context);
        for (const ResultColumn& c : spec.columns) {
            push_back(rows.columns, ResultColumn{.name = AutoString8(c.name), .type = c.type});
        }
        rows.inner.begin(rows.inner.context, ResultSpec{
                                                 .keyspace = spec.keyspace, .table = spec.table, .columns = {&rows.json_column, 1}
        });
    }

    static void json_row(void* context, TArrayView<const ColumnValue> values) {
        JsonRows&   rows = *static_cast<JsonRows*>(context);
        AutoString8 out  = "{"_as;
        for (U64 i = 0; i < rows.columns.length && i < values.length; i++) {
            out = out + (i > 0 ? ", " : "") + json::quote(json::column_key(rows.columns[i].name)) + ": " + json::to_json(values[i], rows.columns[i].type);
        }
        ColumnValue row = ColumnValue{out + "}"};
        rows.inner.row(rows.inner.context, {&row, 1});
    }

    static Failure invalid_paging_state() {
        return Failure{.kind = FailureKind::Invalid, .message = "Invalid value for the paging state"_as};
    }

    // whether `cursor` can be where this SELECT resumes: it comes from the same source and lies
    // within what the SELECT reads
    static bool cursor_fits(const PageCursor& cursor, PageCursor::Source source, const schema::Table& tbl, const RowLocator& locator) {
        if (cursor.source != source) {
            return false;
        }
        auto view = [](const DynamicArray<U8>& bytes) {
            return bytes;
        };
        if (cursor.partition.length > MAX_U16 || cursor.clustering.length > MAX_U16 || cursor.index_key.length > MAX_U16) {
            return false;
        }
        switch (source) {
            case PageCursor::Source::Rows: {
                clustering_compare::ClusteringKeyComparator partition_compare{
                    {tbl.partition_key_specs.ptr, tbl.partition_key_specs.length}
                };
                return cursor.partition.length > 0 && within(locator.pk, view(cursor.partition), partition_compare);
            }
            case PageCursor::Source::Index: {
                const DynamicArray<U8>& prefix = locator.index_key_prefix;
                return cursor.index_key.length >= prefix.length && os::memory_compare(cursor.index_key.ptr, prefix.ptr, prefix.length) == 0;
            }
            case PageCursor::Source::Sorted:
                return cursor.in_position < locator.pk.in_values.length && !cursor.inclusive;
        }
        return false;
    }

    Optional<ResultMetadata> describe_select(const schema::Schema& schema, const Select& stmt, String8 current_keyspace) {
        ResolvedTable resolved = resolve_table(schema, stmt.from, current_keyspace, Access::Read);
        if (resolved.failure) {
            return {};
        }
        auto projection = planner::plan_projection(stmt.select, *resolved.table, EvalContext{});
        if (!projection) {
            return {};
        }
        ResultMetadata metadata{.keyspace = AutoString8(resolved.keyspace_name), .table = AutoString8(stmt.from.table_name), .columns = {}};
        if (stmt.json) {
            push_back(metadata.columns, JsonRows{}.json_column);
        } else {
            metadata.columns = result_columns(stmt, *projection);
        }
        return metadata;
    }

    coroutine::Task<ExecutionResult> execute_select(
        const LocalNode& node, const RecentTraces& traces, const schema::Schema& schema, pager::ReadHandle tx,
        const Select& stmt, EvalContext ctx, String8 current_keyspace, RowSink sink, PageRequest page
    ) {
        ZoneScopedN("engine::select");
        ResolvedTable resolved = resolve_table(schema, stmt.from, current_keyspace, Access::Read);
        if (resolved.failure) {
            co_return move(*resolved.failure);
        }
        String8        ks_name = resolved.keyspace_name;
        schema::Table* tbl     = resolved.table;

        JsonRows json_rows{.inner = sink};
        if (stmt.json) {
            sink = RowSink{.context = &json_rows, .begin = json_begin, .row = json_row, .warn = json_warn};
        }
        U64 limit = MAX_U64;
        if (type_matches_tag<S64>(stmt.limit.value)) {
            if (get<S64>(stmt.limit.value) <= 0) {
                co_return Failure{.kind = FailureKind::Invalid, .message = AutoString8("LIMIT must be strictly positive")};
            }
            limit = U64(get<S64>(stmt.limit.value));
        }
        U64 per_partition_limit = MAX_U64;
        if (type_matches_tag<S64>(stmt.per_partition_limit.value)) {
            if (get<S64>(stmt.per_partition_limit.value) <= 0) {
                co_return Failure{.kind = FailureKind::Invalid, .message = "PER PARTITION LIMIT must be strictly positive"_as};
            }
            per_partition_limit = U64(get<S64>(stmt.per_partition_limit.value));
        }

        auto planned = planner::plan_select(stmt, *tbl, ctx);
        if (!planned) {
            co_return invalid(move(planned.error()));
        }
        const planner::SelectPlan& plan = *planned;
        if (per_partition_limit != MAX_U64 && stmt.distinct) {
            co_return Failure{.kind = FailureKind::Invalid, .message = "PER PARTITION LIMIT is not allowed with SELECT DISTINCT queries"_as};
        }
        if (per_partition_limit != MAX_U64 && plan.projection.is_aggregate && plan.group_by.length == 0) {
            co_return Failure{.kind = FailureKind::Invalid, .message = "PER PARTITION LIMIT is not allowed with aggregate queries."_as};
        }
        const schema::Index* index = nullptr;
        if (plan.locator.index_col_idx) {
            index = find_index(*tbl, *plan.locator.index_col_idx, plan.locator.index_kind);
            if (index == nullptr) {
                co_return server_error("secondary index not found");
            }
        }
        bool by_partition = plan.locator.pk.has_in;

        SelectOutput output = SelectOutput::Stream;
        if (plan.projection.is_aggregate || plan.group_by.length > 0) {
            output = SelectOutput::Aggregate;
        } else if (stmt.order_by && by_partition && index == nullptr) {
            output = SelectOutput::Sorted;
        }
        bool counts_rows_only = output == SelectOutput::Aggregate && plan.group_by.length == 0 && per_partition_limit == MAX_U64 && plan.predicates.length == 0;
        for (const auto& n : plan.projection.nodes) {
            counts_rows_only &= type_matches_tag<planner::SelectNode::AggregateCall>(n.value) && get<planner::SelectNode::AggregateCall>(n.value).kind == functions::Aggregate::CountRows;
        }
        RowRead read = RowRead::Values;
        if (reads_cell_meta(plan.projection)) {
            read = RowRead::ValuesAndCellMeta;
        } else if (counts_rows_only) {
            read = RowRead::Nothing;
        }

        // an aggregate without GROUP BY returns one row, however many rows it reads
        U64                page_size = output == SelectOutput::Aggregate && plan.group_by.length == 0 ? MAX_U64 : max(page.size, U64(1));
        PageCursor::Source source    = PageCursor::Source::Rows;
        if (output == SelectOutput::Sorted) {
            source = PageCursor::Source::Sorted;
        } else if (index != nullptr) {
            source = PageCursor::Source::Index;
        }
        Optional<PagingState> state;
        if (page.state.length > 0) {
            state = decode_paging_state(page.state);
            if (!state || !cursor_fits(state->cursor, source, *tbl, plan.locator) || state->returned >= limit) {
                co_return invalid_paging_state();
            }
        }

        DynamicArray<ResultColumn> columns = result_columns(stmt, plan.projection);
        sink.begin(sink.context, ResultSpec{
                                     .keyspace = ks_name, .table = stmt.from.table_name, .columns = {columns.ptr, columns.length}
        });

        SelectPipeline p{
            .table               = tbl,
            .plan                = &plan,
            .ctx                 = ctx,
            .output              = output,
            .read                = read,
            .limit               = state ? limit - state->returned : limit,
            .per_partition_limit = per_partition_limit,
            .page_size           = page_size,
            .now_unix_ms         = S64(os::unix_ms_now()),
            .sink                = sink,
            .moves_value         = output == SelectOutput::Stream ? movable_outputs(plan.projection) : DynamicArray<bool>{},
        };
        resize(p.moves_value, plan.projection.outputs.length);
        if (state && state->counted_partition.length > 0) {
            if (state->counted_partition.length > MAX_U16) {
                co_return invalid_paging_state();
            }
            p.partition       = key::decode_partition_key(*tbl, state->counted_partition);
            p.partition_count = state->partition_count;
        }
        // sorted output reads every row on each page, and resumes when it sends them
        const PageCursor* cursor   = state && source != PageCursor::Source::Sorted ? &state->cursor : nullptr;
        bool              distinct = stmt.distinct;
        StoredRow         row;
        if (tbl->generated) {
            scan_generated(generate_rows(node, traces, schema, *tbl), plan.locator, distinct, cursor, p, row);
        } else if (index != nullptr) {
            co_await scan_index(tx, tbl, *index, plan.locator, cursor, p, row);
        } else if (by_partition) {
            co_await scan_partitions(tx, tbl, plan.locator, distinct, cursor, p, row);
        } else {
            co_await scan_table(tx, tbl, plan.locator, distinct, cursor, p, row);
        }
        U64 count = finish(p, state && source == PageCursor::Source::Sorted ? &state->cursor : nullptr);
        if (p.error) {
            co_return move(*p.error);
        }
        Rows rows{.count = count};
        if (p.page_full) {
            PagingState next{.returned = (state ? state->returned : 0) + count, .partition_count = 0, .counted_partition = {}, .cursor = move(p.resume)};
            if (per_partition_limit != MAX_U64 && p.partition.length > 0) {
                DynamicArray<Evaluated> pk;
                for (ColumnValue& v : p.partition) {
                    push_back(pk, Evaluated{move(v)});
                }
                next.partition_count   = p.partition_count;
                next.counted_partition = key::encode_partition_key_from_evals(*tbl, {pk.ptr, pk.length});
            }
            rows.paging_state = encode_paging_state(next);
        }
        co_return rows;
    }
}
