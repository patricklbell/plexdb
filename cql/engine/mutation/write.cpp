module;
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.mutation.write;

import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;

import cql.column_types;
import cql.engine.execute.json;
import cql.engine.execute.name_resolution;
import cql.engine.mutation.column_updates;
import cql.engine.plan.values;
import cql.engine.storage.cells;
import cql.engine.storage.io;
import cql.engine.storage.key;
import cql.engine.storage.rows;
import cql.language.column_value;
import cql.language.types;

using namespace cql::column_types;

namespace cql::engine {
    static Unexpected<Failure> fail(AutoString8 message) {
        return Unexpected<Failure>{invalid(move(message))};
    }

    // @note names Cassandra's limit when the key exceeds it, and the storage's otherwise
    static Optional<AutoString8> key_length_error(U64 length, U64 stored_limit) {
        if (length <= stored_limit) {
            return {};
        }
        return "Key length of "_as + plexdb::to_str(length) + " is longer than maximum of " + plexdb::to_str(length > io::MAX_CQL_KEY_VALUE_BYTES ? io::MAX_CQL_KEY_VALUE_BYTES : stored_limit);
    }

    // the cells of `row` in the slots `keep` accepts, or empty when it has none there
    static Optional<cells::Row> cells_in_slots(const schema::Table& tbl, const cells::Row& row, bool (*keep)(const schema::Table*, U64)) {
        cells::Row out = cells::empty_row(tbl.cols.length);
        bool       any = false;
        for (U64 i = 0; i < tbl.cols.length; i++) {
            if (keep(&tbl, i) && cells::is_written(row.cells[i])) {
                out.cells[i]  = row.cells[i];
                out.values[i] = row.values[i];
                any           = true;
            }
        }
        return any ? Optional<cells::Row>{move(out)} : Optional<cells::Row>{};
    }

    // ========================================================================
    // INSERT
    // ========================================================================
    static bool names_column(const DynamicArray<ColumnName>& names, String8 column) {
        for (const ColumnName& name : names) {
            if (name.identifier == column) {
                return true;
            }
        }
        return false;
    }

    // an INSERT that names only the partition key and static columns writes no clustering row
    static bool writes_clustering_row(const schema::Table& tbl, const DynamicArray<ColumnName>& names) {
        for (const ColumnName& name : names) {
            const schema::Column& col = tbl.cols[*schema::find_column(tbl, name.identifier)];
            if (col.key_kind != schema::KeyKind::PartitionKey && !col.is_static) {
                return true;
            }
        }
        return !schema::has_clustering_keys(tbl);
    }

    static Optional<AutoString8> missing_key_part(
        const schema::Table& tbl, const DynamicArray<U64>& key, const DynamicArray<ColumnName>& names
    ) {
        for (U64 ci : key) {
            if (!names_column(names, tbl.cols[ci].name)) {
                return "Missing mandatory PRIMARY KEY part "_as + tbl.cols[ci].name;
            }
        }
        return {};
    }

    static Optional<AutoString8> column_list_error(const schema::Table& tbl, const DynamicArray<ColumnName>& names, U64 value_count) {
        if (names.length != value_count) {
            return "Column count does not match value count"_as;
        }
        for (U64 i = 0; i < names.length; i++) {
            if (!schema::find_column(tbl, names[i].identifier)) {
                return "Undefined column name "_as + names[i].identifier;
            }
            for (U64 j = 0; j < i; j++) {
                if (names[j].identifier == names[i].identifier) {
                    return "Multiple definitions of identifier "_as + names[i].identifier;
                }
            }
        }
        return {};
    }

    static Optional<AutoString8> missing_key_error(const schema::Table& tbl, const DynamicArray<ColumnName>& names) {
        if (auto error = missing_key_part(tbl, tbl.partition_key_col_indices, names)) {
            return error;
        }
        return writes_clustering_row(tbl, names) ? missing_key_part(tbl, tbl.clustering_key_col_indices, names) : Optional<AutoString8>{};
    }

    Optional<Failure> insert_prepare_failure(const schema::Schema& schema, const Insert& stmt, String8 session_keyspace) {
        if (!type_matches_tag<Insert::NamesValues>(stmt.insert_clause)) {
            return {};
        }
        ResolvedTable resolved = resolve_table(schema, stmt.table, session_keyspace, Access::Write);
        if (resolved.failure) {
            return move(resolved.failure);
        }
        const auto&           columns = get<Insert::NamesValues>(stmt.insert_clause);
        Optional<AutoString8> error   = column_list_error(*resolved.table, columns.names, columns.values.length);
        if (!error) {
            error = missing_key_error(*resolved.table, columns.names);
        }
        return error ? Optional<Failure>{invalid(move(*error))} : Optional<Failure>{};
    }

    static Expected<Insert::NamesValues, AutoString8> columns_from_json(
        const Insert::JsonClause& clause, const schema::Table& tbl, const EvalContext& ctx
    ) {
        Optional<ColumnValue> text = io::resolve_evaluated(evaluate(clause.value, ctx), type::create_basic(type::Basic::text), ctx);
        if (!text || !type_matches_tag<AutoString8>(*text)) {
            return Unexpected<AutoString8>{"Got null for INSERT JSON values"_as};
        }
        return json::parse_inserted_object(get<AutoString8>(*text), tbl, clause.default_ == Insert::JsonClause::Default::NUL);
    }

    // @note a string constant for a tuple column is the tuple's string form; in parentheses it is a
    // tuple of one string
    static Expected<Evaluated, AutoString8> evaluate_inserted(const Term& term, const schema::Column& col, const EvalContext& ctx) {
        const Literal* literal = type_matches_tag<Literal>(term.value) ? &get<Literal>(term.value) : nullptr;
        if (!literal || !type_matches_tag<AutoString8>(literal->value) || !type_matches_tag<type::Tuple>(col.type.value) || term.parentheses > 0) {
            return evaluate(term, ctx);
        }
        auto tuple = json::term_from_tuple_string(get<AutoString8>(literal->value), col.type);
        if (!tuple) {
            return Unexpected<AutoString8>{move(tuple.error())};
        }
        return evaluate(*tuple, ctx);
    }

    static U64 text_or_blob_length(const ColumnValue& value) {
        if (type_matches_tag<AutoString8>(value)) {
            return get<AutoString8>(value).length;
        }
        return type_matches_tag<Blob>(value) ? get<Blob>(value).value.length : 0;
    }

    static Optional<AutoString8> inserted_key_error(const schema::Table& tbl, const schema::Column& col, const ColumnValue& value) {
        if (Optional<AutoString8> error = planner::key_value_error(col, value)) {
            return error;
        }
        if (col.key_kind != schema::KeyKind::PartitionKey) {
            return {};
        }
        bool has_length = type_matches_tag<AutoString8>(value) || type_matches_tag<Blob>(value);
        if (has_length && tbl.partition_key_col_indices.length == 1 && text_or_blob_length(value) == 0) {
            return "Key may not be empty"_as;
        }
        return key_length_error(text_or_blob_length(value), io::MAX_CQL_KEY_VALUE_BYTES);
    }

    // the value given to each table column; empty for one the statement does not name or leaves
    // unset
    static Expected<DynamicArray<Optional<ColumnValue>>, AutoString8> inserted_values(
        const schema::Table& tbl, const Insert::NamesValues& columns, const EvalContext& ctx
    ) {
        DynamicArray<Optional<ColumnValue>> values;
        resize(values, tbl.cols.length);
        for (U64 i = 0; i < columns.names.length; i++) {
            U64                   ci     = *schema::find_column(tbl, columns.names[i].identifier);
            const schema::Column& col    = tbl.cols[ci];
            bool                  is_key = col.key_kind != schema::KeyKind::None;
            if (Optional<AutoString8> error = planner::type_hint_error(outer_type_hint_basic(columns.values[i]), col)) {
                return Unexpected<AutoString8>{move(*error)};
            }
            auto evaluated = evaluate_inserted(columns.values[i], col, ctx);
            if (!evaluated) {
                return Unexpected<AutoString8>{move(evaluated.error())};
            }
            if (is_unset(*evaluated)) {
                if (is_key) {
                    return Unexpected<AutoString8>{"Invalid unset value for column "_as + col.name};
                }
                continue;
            }
            auto value = planner::resolve_value(*evaluated, col.name, col.type, ctx);
            if (!value) {
                return Unexpected<AutoString8>{move(value.error())};
            }
            if (Optional<AutoString8> error = is_key ? inserted_key_error(tbl, col, *value) : Optional<AutoString8>{}) {
                return Unexpected<AutoString8>{move(*error)};
            }
            values[ci] = move(*value);
        }
        return values;
    }

    static DynamicArray<U8> clustering_key(const schema::Table& tbl, const DynamicArray<Optional<ColumnValue>>& values) {
        DynamicArray<Evaluated> key;
        for (U64 ci : tbl.clustering_key_col_indices) {
            push_back(key, Evaluated{*values[ci]});
        }
        return key::encode_clustering(tbl, key);
    }

    static PartitionWrite inserted_row(
        const schema::Table& tbl, DynamicArray<Optional<ColumnValue>> values, bool clustering_row,
        const CellStamp& stamp
    ) {
        PartitionWrite write{.pk = {}, .key_values = cells::empty_row(tbl.cols.length).values, .deletions = {}, .static_row = {}, .rows = {}};
        for (U64 ci : tbl.partition_key_col_indices) {
            write.key_values[ci] = *values[ci];
        }
        write.pk = key::encode_partition_key(tbl, write.key_values);

        DynamicArray<U8> ck  = clustering_row ? clustering_key(tbl, values) : DynamicArray<U8>{};
        cells::Row       row = cells::empty_row(tbl.cols.length);
        for (U64 ci = 0; ci < tbl.cols.length; ci++) {
            if (!values[ci] || tbl.cols[ci].key_kind != schema::KeyKind::None) {
                continue;
            }
            bool is_null  = is_stored_as_null(*values[ci], tbl.cols[ci].type);
            row.cells[ci] = stamped_cell(stamp, is_null);
            if (!is_null) {
                row.values[ci] = move(*values[ci]);
            }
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

    WriteResult plan_write(
        const schema::Schema& schema, pager::ReadHandle tx, const EvalContext& ctx, WriteTime time,
        String8 session_keyspace, const UsingParameters& params, const Insert& stmt
    ) {
        ZoneScopedN("engine::plan_insert");
        if (auto error = ttl_error(params)) {
            return fail(move(*error));
        }
        ResolvedTable resolved = resolve_table(schema, stmt.table, session_keyspace, Access::WriteRows);
        if (resolved.failure) {
            return Unexpected<Failure>{move(*resolved.failure)};
        }
        const schema::Table& tbl = *resolved.table;
        if (schema::has_counters(tbl)) {
            return fail("INSERT statements are not allowed on counter tables, use UPDATE instead"_as);
        }

        Insert::NamesValues        from_json;
        const Insert::NamesValues* columns = &from_json;
        if (type_matches_tag<Insert::JsonClause>(stmt.insert_clause)) {
            auto parsed = columns_from_json(get<Insert::JsonClause>(stmt.insert_clause), tbl, ctx);
            if (!parsed) {
                return fail(move(parsed.error()));
            }
            from_json = move(*parsed);
        } else {
            columns = &get<Insert::NamesValues>(stmt.insert_clause);
        }
        if (auto error = column_list_error(tbl, columns->names, columns->values.length)) {
            return fail(move(*error));
        }
        auto values = inserted_values(tbl, *columns, ctx);
        if (!values) {
            return fail(move(values.error()));
        }
        if (auto error = missing_key_error(tbl, columns->names)) {
            return fail(move(*error));
        }
        if (auto error = timestamp_error(tbl, params)) {
            return fail(move(*error));
        }

        CellStamp      stamp  = cell_stamp(params, tbl.options.default_ttl_ms, time);
        PartitionWrite write  = inserted_row(tbl, move(*values), writes_clustering_row(tbl, columns->names), stamp);
        U64            length = max(write.pk.length, write.rows.length > 0 ? write.rows[0].ck.length : 0);
        if (auto error = key_length_error(length, max_stored_key_bytes(tx))) {
            return fail(move(*error));
        }
        return PlannedWrite{.keyspace = resolved.keyspace_name, .table = resolved.table, .stamp = stamp, .change = move(write)};
    }

    // ========================================================================
    // UPDATE and DELETE
    // ========================================================================
    static Optional<AutoString8> longest_key_error(const planner::MutatedRows& rows, U64 stored_limit) {
        U64 longest = 0;
        for (const DynamicArray<U8>& pk : rows.partitions) {
            longest = max(longest, pk.length);
        }
        for (const KeyBounds& range : rows.clustering) {
            longest = max(longest, max(range.begin.length, range.end.length));
        }
        return key_length_error(longest, stored_limit);
    }

    static WriteResult planned_mutation(
        const ResolvedTable& resolved, pager::ReadHandle tx, Expected<planner::MutationPlan, AutoString8> plan,
        const CellStamp& stamp
    ) {
        if (!plan) {
            return fail(move(plan.error()));
        }
        if (auto error = longest_key_error(plan->rows, max_stored_key_bytes(tx))) {
            return fail(move(*error));
        }
        return PlannedWrite{.keyspace = resolved.keyspace_name, .table = resolved.table, .stamp = stamp, .change = move(*plan)};
    }

    WriteResult plan_write(
        const schema::Schema& schema, pager::ReadHandle tx, const EvalContext& ctx, WriteTime time,
        String8 session_keyspace, const UsingParameters& params, const Update& stmt
    ) {
        ZoneScopedN("engine::plan_update");
        if (auto error = ttl_error(params)) {
            return fail(move(*error));
        }
        ResolvedTable resolved = resolve_table(schema, stmt.table, session_keyspace, Access::WriteRows);
        if (resolved.failure) {
            return Unexpected<Failure>{move(*resolved.failure)};
        }
        if (auto error = timestamp_error(*resolved.table, params)) {
            return fail(move(*error));
        }
        return planned_mutation(
            resolved, tx, planner::plan_update(stmt, *resolved.table, ctx),
            cell_stamp(params, resolved.table->options.default_ttl_ms, time)
        );
    }

    WriteResult plan_write(
        const schema::Schema& schema, pager::ReadHandle tx, const EvalContext& ctx, WriteTime time,
        String8 session_keyspace, const UsingParameters& params, const Delete& stmt
    ) {
        ZoneScopedN("engine::plan_delete");
        for (const UpdateParameter& parameter : params) {
            if (parameter.kind == UpdateParameter::Kind::TTL) {
                return fail("DELETE USING TTL is not implemented"_as);
            }
        }
        ResolvedTable resolved = resolve_table(schema, stmt.table, session_keyspace, Access::WriteRows);
        if (resolved.failure) {
            return Unexpected<Failure>{move(*resolved.failure)};
        }
        if (auto error = timestamp_error(*resolved.table, params)) {
            return fail(move(*error));
        }
        return planned_mutation(resolved, tx, planner::plan_delete(stmt, *resolved.table, ctx), cell_stamp(params, 0, time));
    }

    // ========================================================================
    // applying
    // ========================================================================
    static DynamicArray<ColumnValue> partition_key_values(const schema::Table& tbl, const DynamicArray<U8>& pk) {
        DynamicArray<ColumnValue> values  = cells::empty_row(tbl.cols.length).values;
        DynamicArray<ColumnValue> decoded = key::decode_partition_key(tbl, pk);
        for (U64 i = 0; i < decoded.length; i++) {
            values[tbl.partition_key_col_indices[i]] = move(decoded[i]);
        }
        return values;
    }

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
        if (reads_row(updates)) {
            current = co_await read_live_row(tx, &tbl, write.pk, ck.is_equality ? ck.begin : DynamicArray<U8>{});
        }
        auto update = updated_cells(tbl, move(current), updates, stamp);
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
        if (Optional<AutoString8> error = oversized_key_error(tx, tbl, write)) {
            co_return error;
        }
        co_await apply_partition_write(tx, tbl, write, now_ms);
        co_return Optional<AutoString8>{};
    }

    static coroutine::Task<Optional<AutoString8>> apply_mutation(
        pager::WriteHandle tx, schema::Table* tbl, const planner::MutationPlan& plan, const CellStamp& stamp
    ) {
        for (const DynamicArray<U8>& pk : plan.rows.partitions) {
            for (const KeyBounds& ck : plan.rows.clustering) {
                PartitionWrite write{.pk = pk, .key_values = partition_key_values(*tbl, pk), .deletions = {}, .static_row = {}, .rows = {}};
                if (type_matches_tag<planner::DeleteRows>(plan.change)) {
                    delete_range(write, *tbl, ck, stamped_deletion(stamp));
                } else if (Optional<AutoString8> error = co_await update_row(tx, write, *tbl, ck, get<DynamicArray<planner::ColumnUpdate>>(plan.change), stamp)) {
                    co_return error;
                }
                if (Optional<AutoString8> error = co_await apply_partition(tx, tbl, write, stamp.now_ms)) {
                    co_return error;
                }
            }
        }
        co_return Optional<AutoString8>{};
    }

    coroutine::Task<Optional<Failure>> apply_write(pager::WriteHandle tx, const PlannedWrite& write) {
        ZoneScopedN("engine::apply_write");
        Optional<AutoString8> error;
        if (type_matches_tag<PartitionWrite>(write.change)) {
            error = co_await apply_partition(tx, write.table, get<PartitionWrite>(write.change), write.stamp.now_ms);
        } else {
            error = co_await apply_mutation(tx, write.table, get<planner::MutationPlan>(write.change), write.stamp);
        }
        co_return error ? Optional<Failure>{invalid(move(*error))} : Optional<Failure>{};
    }
}
