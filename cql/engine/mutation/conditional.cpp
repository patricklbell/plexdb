module;
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.mutation.conditional;

import plexdb.dynamic.tagged_union;
import plexdb.sort;
import plexdb.tagged_union;

import cql.column_types;
import cql.engine.execute.name_resolution;
import cql.engine.plan.mutation_plan;
import cql.engine.storage.cells;
import cql.engine.storage.key;
import cql.engine.storage.partition;
import cql.engine.storage.rows;
import cql.language.types;

using namespace cql::column_types;

namespace cql::engine {
    static Unexpected<Failure> fail(AutoString8 message) {
        return Unexpected<Failure>{invalid(move(message))};
    }

    bool is_conditional(const Insert& stmt) {
        return stmt.if_not_exists;
    }

    bool is_conditional(const Update& stmt) {
        return bool(stmt.if_);
    }

    bool is_conditional(const Delete& stmt) {
        return bool(stmt.if_);
    }

    // ========================================================================
    // planning
    // ========================================================================
    // `kind` names the statement in messages: "updates" or "deletions"
    static Expected<CheckedRow, Failure> checked_row(const PlannedWrite& write, bool conditional, String8 kind) {
        bool has_clustering = schema::has_clustering_keys(*write.table);
        if (type_matches_tag<PartitionWrite>(write.change)) {
            const auto& partition = get<PartitionWrite>(write.change);
            bool        is_static = partition.rows.length == 0;
            return CheckedRow{.pk = partition.pk, .ck = is_static ? DynamicArray<U8>{} : partition.rows[0].ck, .is_static = is_static};
        }
        const planner::MutatedRows& rows = get<planner::MutationPlan>(write.change).rows;
        if (rows.lists_partitions) {
            return fail("IN on the partition key is not supported with conditional "_as + kind);
        }
        if (conditional && rows.lists_clustering) {
            return fail("IN on the clustering key columns is not supported with conditional "_as + kind);
        }
        bool names_row = rows.clustering.length == 1 && rows.clustering[0].is_equality;
        return CheckedRow{.pk = rows.partitions[0], .ck = names_row ? rows.clustering[0].begin : DynamicArray<U8>{}, .is_static = has_clustering && !names_row};
    }

    static bool checks_regular_column(const RowCheck& check, const schema::Table& tbl) {
        if (type_matches_tag<IfAllHold>(check)) {
            for (const ResolvedCondition& condition : get<IfAllHold>(check)) {
                if (!tbl.cols[condition.col_idx].is_static) {
                    return true;
                }
            }
        }
        return false;
    }

    static ConditionalResult plan_conditional_statement(
        const schema::Schema& schema, pager::ReadHandle tx, const EvalContext& ctx, WriteTime time,
        String8 session_keyspace, const UsingParameters& params, const auto& stmt
    ) {
        using Statement            = Decay<decltype(stmt)>;
        constexpr bool deletes     = SameAs<Statement, Delete>;
        const bool     conditional = is_conditional(stmt);
        if (conditional && has_timestamp(params)) {
            return fail("Cannot provide custom timestamp for conditional updates"_as);
        }
        Optional<RowCheck> check;
        if constexpr (SameAs<Statement, Insert>) {
            check = conditional ? Optional<RowCheck>{IfRowNotExists{}} : Optional<RowCheck>{};
        } else if (conditional) {
            ResolvedTable resolved = resolve_table(schema, stmt.table, session_keyspace, Access::WriteRows);
            if (resolved.failure) {
                return Unexpected<Failure>{move(*resolved.failure)};
            }
            auto conditions = resolve_check(*stmt.if_, *resolved.table, ctx);
            if (!conditions) {
                return Unexpected<Failure>{move(conditions.error())};
            }
            check = move(*conditions);
        }
        auto write = plan_write(schema, tx, ctx, time, session_keyspace, params, stmt);
        if (!write) {
            return Unexpected<Failure>{move(write.error())};
        }
        const schema::Table& tbl = *write->table;
        auto                 row = checked_row(*write, conditional, deletes ? "deletions" : "updates");
        if (!row) {
            return Unexpected<Failure>{move(row.error())};
        }
        if (check && schema::has_counters(tbl)) {
            return fail("Conditional updates are not supported on counter tables"_as);
        }
        if (check && !SameAs<Statement, Insert> && row->is_static) {
            if (type_matches_tag<planner::DeleteRows>(get<planner::MutationPlan>(write->change).change)) {
                return fail("DELETE statements must restrict all PRIMARY KEY columns with equality relations in order to delete non static columns"_as);
            }
            if (checks_regular_column(*check, tbl)) {
                return fail(deletes ? "DELETE statements must restrict all PRIMARY KEY columns with equality relations in order to use IF conditions on non static columns"_as : "Some clustering keys are missing: "_as + tbl.cols[tbl.clustering_key_col_indices[0]].name);
            }
        }
        return ConditionalWrite{.write = move(*write), .row = move(*row), .check = move(check)};
    }

    ConditionalResult plan_conditional(
        const schema::Schema& schema, pager::ReadHandle tx, const EvalContext& ctx, WriteTime time,
        String8 session_keyspace, const UsingParameters& params, const Insert& stmt
    ) {
        return plan_conditional_statement(schema, tx, ctx, time, session_keyspace, params, stmt);
    }

    ConditionalResult plan_conditional(
        const schema::Schema& schema, pager::ReadHandle tx, const EvalContext& ctx, WriteTime time,
        String8 session_keyspace, const UsingParameters& params, const Update& stmt
    ) {
        return plan_conditional_statement(schema, tx, ctx, time, session_keyspace, params, stmt);
    }

    ConditionalResult plan_conditional(
        const schema::Schema& schema, pager::ReadHandle tx, const EvalContext& ctx, WriteTime time,
        String8 session_keyspace, const UsingParameters& params, const Delete& stmt
    ) {
        return plan_conditional_statement(schema, tx, ctx, time, session_keyspace, params, stmt);
    }

    // ========================================================================
    // checking
    // ========================================================================
    struct ReadRow {
        // one value per table column, key columns included; Null where absent
        DynamicArray<ColumnValue> values;
        DynamicArray<U8>          ck; // empty for a static row
        bool                      exists;
        bool                      has_static_values;
    };

    static DynamicArray<ColumnValue> values_with_keys(
        const schema::Table& tbl, cells::Row row, const DynamicArray<U8>& pk, const DynamicArray<U8>& ck
    ) {
        DynamicArray<ColumnValue> values    = move(row.values);
        DynamicArray<ColumnValue> pk_values = key::decode_partition_key(tbl, pk);
        DynamicArray<ColumnValue> ck_values = ck.length > 0 ? key::decode_clustering(tbl, ck) : DynamicArray<ColumnValue>{};
        for (U64 i = 0; i < pk_values.length; i++) {
            values[tbl.partition_key_col_indices[i]] = move(pk_values[i]);
        }
        for (U64 i = 0; i < ck_values.length; i++) {
            values[tbl.clustering_key_col_indices[i]] = move(ck_values[i]);
        }
        return values;
    }

    // @note a static row is reported with the partition's first live row: always for a batch, and
    // for a statement when no static column has a value
    static coroutine::Task<ReadRow> read_row(
        pager::ReadHandle tx, const schema::Table& tbl, const CheckedRow& checked, S64 now_ms, ConditionalForm form
    ) {
        cells::Row       row               = co_await read_live_row(tx, &tbl, checked.pk, checked.ck);
        DynamicArray<U8> ck                = checked.ck;
        bool             has_static_values = false;
        for (U64 ci : tbl.static_col_indices) {
            has_static_values = has_static_values || cells::has_value(row, ci);
        }
        bool exists = has_static_values;
        if (!checked.is_static) {
            exists = cells::row_liveness(row, liveness_slots(&tbl), now_ms).live;
        } else if (form == ConditionalForm::Batch || !has_static_values) {
            if (Optional<LiveRow> first = co_await read_first_live_row(tx, &tbl, checked.pk, now_ms)) {
                ck  = move(first->ck);
                row = move(first->row);
            }
        }
        DynamicArray<ColumnValue> values = values_with_keys(tbl, move(row), checked.pk, ck);
        co_return ReadRow{.values = move(values), .ck = move(ck), .exists = exists, .has_static_values = has_static_values};
    }

    static bool check_holds(const RowCheck& check, const ReadRow& row) {
        if (type_matches_tag<IfRowNotExists>(check)) {
            return !row.exists;
        }
        if (type_matches_tag<IfRowExists>(check)) {
            return row.exists;
        }
        for (const ResolvedCondition& condition : get<IfAllHold>(check)) {
            if (!condition_holds(condition, row.values[condition.col_idx])) {
                return false;
            }
        }
        return true;
    }

    // ========================================================================
    // reporting
    // ========================================================================
    // whether there is a row to report for a check
    static bool reports_row(const ConditionalWrite& write, const ReadRow& row) {
        if (row.exists || !type_matches_tag<IfAllHold>(*write.check)) {
            return row.exists;
        }
        for (const ResolvedCondition& condition : get<IfAllHold>(*write.check)) {
            if (write.write.table->cols[condition.col_idx].is_static && row.has_static_values) {
                return true;
            }
        }
        return write.row.is_static && row.ck.length > 0;
    }

    static void push_unique(DynamicArray<U64>& cols, U64 ci) {
        if (!contains(cols, ci)) {
            push_back(cols, ci);
        }
    }

    // the columns the conditions name, regular before static, or every column for IF EXISTS and IF
    // NOT EXISTS; a batch's start with the primary key
    static DynamicArray<U64> reported_columns(
        const schema::Table& tbl, ConditionalForm form, const DynamicArray<ConditionalWrite>& writes
    ) {
        DynamicArray<U64> cols;
        if (form == ConditionalForm::Batch) {
            cols = tbl.partition_key_col_indices;
            for (U64 ci : tbl.clustering_key_col_indices) {
                push_back(cols, ci);
            }
        }
        for (const ConditionalWrite& write : writes) {
            if (write.check && !type_matches_tag<IfAllHold>(*write.check)) {
                for (U64 ci : tbl.select_star_col_indices) {
                    push_unique(cols, ci);
                }
                return cols;
            }
        }
        for (const ConditionalWrite& write : writes) {
            DynamicArray<U64> static_cols;
            for (const ResolvedCondition& condition : write.check ? get<IfAllHold>(*write.check) : IfAllHold{}) {
                push_unique(tbl.cols[condition.col_idx].is_static ? static_cols : cols, condition.col_idx);
            }
            for (U64 ci : static_cols) {
                push_unique(cols, ci);
            }
        }
        return cols;
    }

    // the distinct rows checked, in clustering order. An empty key, a static row's, sorts first
    static DynamicArray<ReadRow> reported_rows(
        const schema::Table& tbl, const DynamicArray<ConditionalWrite>& writes, const DynamicArray<ReadRow>& reads
    ) {
        DynamicArray<ReadRow> rows;
        for (U64 i = 0, read = 0; i < writes.length; i++) {
            if (!writes[i].check) {
                continue;
            }
            const ReadRow& row  = reads[read++];
            bool           seen = false;
            for (const ReadRow& reported : rows) {
                seen = seen || reported.ck == row.ck;
            }
            if (!seen && reports_row(writes[i], row)) {
                push_back(rows, row);
            }
        }
        sort::sort<ReadRow, U64>(rows, [&](const ReadRow& a, const ReadRow& b) {
            return a.ck.length == 0 || b.ck.length == 0 ? a.ck.length < b.ck.length : key::compare_clustering(tbl, a.ck, b.ck) == Ordering::Less;
        });
        return rows;
    }

    static U64 send_outcome(
        RowSink sink, const PlannedWrite& target, bool applied, const DynamicArray<U64>& cols,
        const DynamicArray<ReadRow>& rows
    ) {
        const schema::Table&       tbl = *target.table;
        DynamicArray<ResultColumn> columns;
        push_back(columns, ResultColumn{.name = "[applied]"_as, .type = type::create_basic(type::Basic::boolean)});
        for (U64 ci : cols) {
            push_back(columns, ResultColumn{.name = tbl.cols[ci].name, .type = tbl.cols[ci].type});
        }
        sink.begin(sink.context, ResultSpec{.keyspace = target.keyspace, .table = tbl.name, .columns = columns});
        DynamicArray<ColumnValue> values;
        push_back(values, ColumnValue{U8(applied)});
        if (rows.length == 0) {
            sink.row(sink.context, values);
            return 1;
        }
        for (const ReadRow& row : rows) {
            resize(values, 1_u64);
            for (U64 ci : cols) {
                push_back(values, row.values[ci]);
            }
            sink.row(sink.context, values);
        }
        return rows.length;
    }

    coroutine::Task<ExecutionResult> execute_conditional(
        pager::WriteHandle tx, RowSink sink, S64 now_ms, ConditionalForm form,
        const DynamicArray<ConditionalWrite>& writes
    ) {
        ZoneScopedN("engine::conditional");
        const PlannedWrite& target = writes[0].write;
        for (const ConditionalWrite& write : writes) {
            if (write.write.table != target.table) {
                co_return invalid("Batch with conditions cannot span multiple tables"_as);
            }
            if (write.row.pk != writes[0].row.pk) {
                co_return invalid("Batch with conditions cannot span multiple partitions"_as);
            }
        }

        DynamicArray<ReadRow> reads;
        bool                  applied = true;
        for (const ConditionalWrite& write : writes) {
            if (write.check) {
                push_back(reads, co_await read_row(tx, *target.table, write.row, now_ms, form));
                applied = applied && check_holds(*write.check, reads[reads.length - 1]);
            }
        }
        if (!applied) {
            DynamicArray<ReadRow> rows = reported_rows(*target.table, writes, reads);
            DynamicArray<U64>     cols = rows.length > 0 ? reported_columns(*target.table, form, writes) : DynamicArray<U64>{};
            co_return Rows{.count = send_outcome(sink, target, false, cols, rows)};
        }
        for (const ConditionalWrite& write : writes) {
            if (Optional<Failure> failure = co_await apply_write(tx, write.write)) {
                co_return move(*failure);
            }
        }
        co_return Rows{.count = send_outcome(sink, target, true, {}, {})};
    }
}
