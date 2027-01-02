module;
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.mutation.write;

import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;

import cql.column_types;
import cql.engine.execute.name_resolution;
import cql.engine.mutation.column_updates;
import cql.engine.storage.cells;
import cql.engine.storage.key;
import cql.engine.storage.rows;
import cql.language.column_value;
import cql.language.types;

using namespace cql::column_types;

namespace cql::engine {
    // the cells of `row` in the slots `keep` accepts, or empty when it has none there
    static Optional<cells::Row> cells_in_slots(const schema::Table& tbl, const cells::Row& row, bool (*keep)(const schema::Table*, U64)) {
        cells::Row out = cells::empty_row(tbl.cols.length);
        bool       any = false;
        for (U64 i = 0; i < tbl.cols.length; i++) {
            if (keep(&tbl, i) && cells::is_written(row.cells[i])) {
                out.cells[i]    = row.cells[i];
                out.values[i]   = row.values[i];
                out.elements[i] = row.elements[i];
                any             = true;
            }
        }
        return any ? Optional<cells::Row>{move(out)} : Optional<cells::Row>{};
    }

    // ========================================================================
    // INSERT
    // ========================================================================
    static DynamicArray<U8> clustering_key(const schema::Table& tbl, const planner::InsertedValues& values) {
        DynamicArray<ColumnValue> key;
        for (U64 ci : tbl.clustering_key_col_indices) {
            push_back(key, *values[ci]);
        }
        return key::encode_clustering(tbl, key);
    }

    static PartitionWrite inserted_row(
        const schema::Table& tbl, planner::InsertedValues values, bool clustering_row,
        const CellStamp& stamp
    ) {
        DynamicArray<ColumnValue> key_values = cells::empty_row(tbl.cols.length).values;
        for (U64 ci : tbl.partition_key_col_indices) {
            key_values[ci] = *values[ci];
        }
        PartitionWrite write{.pk = key::encode_partition_key(tbl, key_values), .deletions = {}, .static_row = {}, .rows = {}};

        DynamicArray<U8> ck  = clustering_row ? clustering_key(tbl, values) : DynamicArray<U8>{};
        cells::Row       row = cells::empty_row(tbl.cols.length);
        for (U64 ci = 0; ci < tbl.cols.length; ci++) {
            if (!values[ci] || tbl.cols[ci].key_kind != schema::KeyKind::None) {
                continue;
            }
            assign_column(row, ci, move(*values[ci]), tbl.cols[ci].type, stamp);
        }
        write.static_row = cells_in_slots(tbl, row, is_static_slot);
        if (clustering_row) {
            Optional<cells::Row> regular = cells_in_slots(tbl, row, is_regular_slot);
            cells::Row           cells   = regular ? move(*regular) : cells::empty_row(tbl.cols.length);
            cells.marker                 = cells::RowMarker{.ts_us = stamp.ts_us, .expiry_ms = stamp.expiry_ms};
            push_back(write.rows, RowWrite{.ck = move(ck), .row = move(cells)});
        }
        return write;
    }

    static Expected<PartitionWrite, AutoString8> bind_partition(const WritePlan& plan, const CellStamp& stamp, const EvalContext& ctx) {
        const schema::Table& tbl = *plan.table;
        if (type_matches_tag<const Insert::JsonClause*>(plan.change)) {
            auto inserted = planner::bind_insert_json(*get<const Insert::JsonClause*>(plan.change), tbl, ctx);
            if (!inserted) {
                return Unexpected<AutoString8>{move(inserted.error())};
            }
            return inserted_row(tbl, move(inserted->values), inserted->writes_clustering_row, stamp);
        }
        const auto& insert = get<planner::InsertPlan>(plan.change);
        auto        values = planner::bind_insert(insert, tbl, ctx);
        if (!values) {
            return Unexpected<AutoString8>{move(values.error())};
        }
        return inserted_row(tbl, move(*values), insert.writes_clustering_row, stamp);
    }

    // ========================================================================
    // planning
    // ========================================================================
    bool is_conditional(const WritePlan& plan) {
        return plan.check.has_value();
    }

    static Expected<WritePlan, Failure> plan_table_write(
        const schema::Schema& schema, const TableName& name, String8 session_keyspace, const UsingParameters& params, bool conditional
    ) {
        ResolvedTable resolved = resolve_table(schema, name, session_keyspace, Access::Write);
        if (resolved.failure) {
            return Unexpected<Failure>{move(*resolved.failure)};
        }
        const bool counters = schema::has_counters(*resolved.table);
        if (counters && has_timestamp(params)) {
            return fail("Cannot provide custom timestamp for counter updates"_as);
        }
        if (conditional && has_timestamp(params)) {
            return fail("Cannot provide custom timestamp for conditional updates"_as);
        }
        if (conditional && counters) {
            return fail("Conditional updates are not supported on counter tables"_as);
        }
        return WritePlan{
            .keyspace         = resolved.keyspace,
            .table            = resolved.table,
            .using_parameters = &params,
            .default_ttl_ms   = resolved.table->options.default_ttl_ms,
            .change           = {},
            .check            = {},
        };
    }

    Expected<WritePlan, Failure> plan_write(const schema::Schema& schema, const Insert& stmt, String8 session_keyspace) {
        auto plan = plan_table_write(schema, stmt.table, session_keyspace, stmt.using_parameters, stmt.if_not_exists);
        if (!plan) {
            return plan;
        }
        if (schema::has_counters(*plan->table)) {
            return fail("INSERT statements are not allowed on counter tables, use UPDATE instead"_as);
        }
        if (stmt.if_not_exists) {
            plan->check = CheckPlan{IfRowNotExists{}};
        }
        if (type_matches_tag<Insert::JsonClause>(stmt.insert_clause)) {
            plan->change = &get<Insert::JsonClause>(stmt.insert_clause);
            return plan;
        }
        auto insert = planner::plan_insert(get<Insert::NamesValues>(stmt.insert_clause), *plan->table);
        if (!insert) {
            return fail(move(insert.error()));
        }
        plan->change = move(*insert);
        return plan;
    }

    static bool checks_regular_column(const CheckPlan& check, const schema::Table& tbl) {
        if (type_matches_tag<IfAllHoldPlan>(check)) {
            for (const PlannedCondition& condition : get<IfAllHoldPlan>(check)) {
                if (!tbl.cols[condition.col_idx].is_static) {
                    return true;
                }
            }
        }
        return false;
    }

    // why IF cannot apply to the row of `mutation`, or empty
    // @note `kind` is "updates" or "deletions"
    static Optional<AutoString8> checked_rows_error(const planner::MutationPlan& mutation, const CheckPlan& check, const schema::Table& tbl, String8 kind) {
        if (mutation.rows.lists_partitions) {
            return "IN on the partition key is not supported with conditional "_as + kind;
        }
        if (mutation.rows.lists_clustering) {
            return "IN on the clustering key columns is not supported with conditional "_as + kind;
        }
        if (mutation.rows.names_rows) {
            return {};
        }
        const bool deletes = kind == "deletions";
        if (type_matches_tag<planner::DeleteRows>(mutation.change)) {
            return "DELETE statements must restrict all PRIMARY KEY columns with equality relations in order to delete non static columns"_as;
        }
        if (!checks_regular_column(check, tbl)) {
            return {};
        }
        return deletes ? "DELETE statements must restrict all PRIMARY KEY columns with equality relations in order to use IF conditions on non static columns"_as
                       : "Some clustering keys are missing: "_as + tbl.cols[tbl.clustering_key_col_indices[0]].name;
    }

    static Expected<WritePlan, Failure> plan_mutation(
        const schema::Schema& schema, const auto& stmt, String8 session_keyspace, auto&& plan_change, String8 kind
    ) {
        auto plan = plan_table_write(schema, stmt.table, session_keyspace, stmt.using_parameters, stmt.if_.has_value());
        if (!plan) {
            return plan;
        }
        const schema::Table& tbl = *plan->table;
        if (stmt.if_) {
            auto check = plan_check(*stmt.if_, tbl);
            if (!check) {
                return Unexpected<Failure>{move(check.error())};
            }
            plan->check = move(*check);
        }
        Expected<planner::MutationPlan, AutoString8> mutation = plan_change(stmt, tbl);
        if (!mutation) {
            return fail(move(mutation.error()));
        }
        if (plan->check) {
            if (Optional<AutoString8> error = checked_rows_error(*mutation, *plan->check, tbl, kind)) {
                return fail(move(*error));
            }
        }
        plan->change = move(*mutation);
        return plan;
    }

    Expected<WritePlan, Failure> plan_write(const schema::Schema& schema, const Update& stmt, String8 session_keyspace) {
        return plan_mutation(schema, stmt, session_keyspace, planner::plan_update, "updates");
    }

    Expected<WritePlan, Failure> plan_write(const schema::Schema& schema, const Delete& stmt, String8 session_keyspace) {
        for (const UpdateParameter& parameter : stmt.using_parameters) {
            if (parameter.kind == UpdateParameter::Kind::TTL) {
                return Unexpected<Failure>{
                    Failure{.kind = FailureKind::SyntaxError, .message = "DELETE takes USING TIMESTAMP, not TTL"_as}
                };
            }
        }
        auto plan = plan_mutation(schema, stmt, session_keyspace, planner::plan_delete, "deletions");
        if (plan) {
            plan->default_ttl_ms = 0;
        }
        return plan;
    }

    // ========================================================================
    // binding
    // ========================================================================
    static U64 longest_key(const PartitionWrite& write) {
        return max(write.pk.length, write.rows.length > 0 ? write.rows[0].ck.length : 0);
    }

    static U64 longest_key(const planner::BoundMutation& mutation) {
        U64 longest = 0;
        for (const DynamicArray<U8>& pk : *mutation.locator.partitions) {
            longest = max(longest, pk.length);
        }
        for (const KeyBounds& range : mutation.locator.clustering) {
            longest = max(longest, max(range.begin.length, range.end.length));
        }
        return longest;
    }

    Expected<BoundWrite, Failure> bind_write(
        const WritePlan& plan, const EvalContext& ctx, WriteTime time, Optional<S64> batch_timestamp_us
    ) {
        ZoneScopedN("engine::bind_write");
        auto params = bind_parameters(*plan.using_parameters, ctx);
        if (!params) {
            return fail(move(params.error()));
        }
        if (batch_timestamp_us) {
            params->timestamp_us = batch_timestamp_us;
        }
        if (Optional<AutoString8> error = parameters_error(*plan.table, *params)) {
            return fail(move(*error));
        }
        BoundWrite write{.keyspace = plan.keyspace->name, .table = plan.table, .stamp = cell_stamp(*params, plan.default_ttl_ms, time), .change = {}};
        auto       bind_change = [&](auto change) -> Optional<AutoString8> {
            if (!change) {
                return move(change.error());
            }
            if (Optional<AutoString8> error = key_length_error(longest_key(*change))) {
                return error;
            }
            write.change = move(*change);
            return {};
        };
        Optional<AutoString8> error = type_matches_tag<planner::MutationPlan>(plan.change)
                                        ? bind_change(planner::bind_mutation(get<planner::MutationPlan>(plan.change), *plan.table, ctx))
                                        : bind_change(bind_partition(plan, write.stamp, ctx));
        if (error) {
            return fail(move(*error));
        }
        return write;
    }

    // ========================================================================
    // applying
    // ========================================================================
    static void delete_range(PartitionWrite& write, const schema::Table& tbl, const KeyBounds& range, cells::Deletion deletion) {
        if (range.is_equality) {
            cells::Row row = cells::empty_row(tbl.cols.length);
            row.deletion   = deletion;
            push_back(write.rows, RowWrite{.ck = range.begin, .row = move(row)});
        } else if (!range.has_begin && !range.has_end) {
            write.deletions.partition = deletion;
        } else {
            cells::add_range_tombstone(write.deletions, cells::RangeTombstone{
                                                            .start    = {.present = range.has_begin, .inclusive = range.begin_inclusive, .key = range.begin},
                                                            .end      = {  .present = range.has_end,   .inclusive = range.end_inclusive,   .key = range.end},
                                                            .deletion = deletion,
            });
        }
    }

    // @note `ck` names a row, or is no equality when the updates write only static columns
    static coroutine::Task<Optional<AutoString8>> update_row(
        pager::WriteHandle tx, PartitionWrite& write, const schema::Table& tbl, const KeyBounds& ck,
        const DynamicArray<planner::ColumnUpdate>& updates, const CellStamp& stamp
    ) {
        const bool names_row = ck.is_equality || !schema::has_clustering_keys(tbl);
        cells::Row current   = cells::empty_row(tbl.cols.length);
        if (reads_row(tbl, updates)) {
            current = co_await read_live_row(tx, &tbl, write.pk, ck.is_equality ? ck.begin : DynamicArray<U8>{}, stamp.now_ms);
        }
        auto update = updated_cells(tbl, current, updates, stamp);
        if (!update) {
            co_return move(update.error());
        }
        write.static_row = cells_in_slots(tbl, *update, is_static_slot);
        if (Optional<cells::Row> regular = names_row ? cells_in_slots(tbl, *update, is_regular_slot) : Optional<cells::Row>{}) {
            push_back(write.rows, RowWrite{.ck = ck.begin, .row = move(*regular)});
        }
        co_return Optional<AutoString8>{};
    }

    static coroutine::Task<Optional<AutoString8>> apply_partition(
        pager::WriteHandle tx, schema::Table* tbl, const PartitionWrite& write, S64 now_ms
    ) {
        if (Optional<AutoString8> error = oversized_key_error(tbl, write)) {
            co_return error;
        }
        co_await apply_partition_write(tx, tbl, write, now_ms);
        co_return Optional<AutoString8>{};
    }

    static coroutine::Task<Optional<AutoString8>> apply_mutation(
        pager::WriteHandle tx, schema::Table* tbl, const planner::BoundMutation& mutation, const CellStamp& stamp
    ) {
        for (const DynamicArray<U8>& pk : *mutation.locator.partitions) {
            for (const KeyBounds& ck : mutation.locator.clustering) {
                PartitionWrite write{.pk = pk, .deletions = {}, .static_row = {}, .rows = {}};
                if (type_matches_tag<planner::DeleteRows>(mutation.change)) {
                    delete_range(write, *tbl, ck, stamped_deletion(stamp));
                } else if (Optional<AutoString8> error = co_await update_row(tx, write, *tbl, ck, get<DynamicArray<planner::ColumnUpdate>>(mutation.change), stamp)) {
                    co_return error;
                }
                if (Optional<AutoString8> error = co_await apply_partition(tx, tbl, write, stamp.now_ms)) {
                    co_return error;
                }
            }
        }
        co_return Optional<AutoString8>{};
    }

    static KeyView key_view(const DynamicArray<U8>& key) {
        return {key.ptr, U16(key.length)};
    }

    coroutine::Task<void> preload_write(pager::ReadHandle tx, const WritePlan& plan, EvalContext ctx) {
        ZoneScopedN("engine::preload_write");
        auto bound = bind_write(plan, ctx, WriteTime{});
        if (!bound) {
            co_return;
        }
        const BoundWrite& write = *bound;
        if (type_matches_tag<PartitionWrite>(write.change)) {
            const PartitionWrite& partition = get<PartitionWrite>(write.change);
            KeyView               ck        = partition.rows.length > 0 ? key_view(partition.rows[0].ck) : KeyView{};
            co_await preload_partition(tx, write.table, key_view(partition.pk), ck);
            co_return;
        }
        const RowLocator& locator = get<planner::BoundMutation>(write.change).locator;
        for (const DynamicArray<U8>& pk : *locator.partitions) {
            for (const KeyBounds& range : locator.clustering) {
                co_await preload_partition(tx, write.table, key_view(pk), key_view(range.begin));
            }
        }
    }

    coroutine::Task<Optional<Failure>> apply_write(pager::WriteHandle tx, const BoundWrite& write) {
        ZoneScopedN("engine::apply_write");
        Optional<AutoString8> error;
        if (type_matches_tag<PartitionWrite>(write.change)) {
            error = co_await apply_partition(tx, write.table, get<PartitionWrite>(write.change), write.stamp.now_ms);
        } else {
            error = co_await apply_mutation(tx, write.table, get<planner::BoundMutation>(write.change), write.stamp);
        }
        co_return error ? Optional<Failure>{invalid(move(*error))} : Optional<Failure>{};
    }
}
