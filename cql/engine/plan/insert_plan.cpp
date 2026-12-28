module cql.engine.plan.insert_plan;

import plexdb.dynamic.tagged_union;
import plexdb.tagged_union;

import cql.engine.execute.json;
import cql.engine.storage.io;
import cql.language.types;

namespace cql::planner {
    static Unexpected<AutoString8> fail(AutoString8 message) {
        return Unexpected<AutoString8>{move(message)};
    }

    // ========================================================================
    // planning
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

    // @note a string constant for a tuple column is the tuple's string form; in parentheses it is a
    // tuple of one string
    static Expected<PlannedValue, AutoString8> plan_inserted(const Term& term, const schema::Column& col) {
        const Literal* literal = type_matches_tag<Literal>(term.value) ? &get<Literal>(term.value) : nullptr;
        if (!literal || !type_matches_tag<AutoString8>(literal->value) || !type_matches_tag<type::Tuple>(col.type.value) || term.parentheses > 0) {
            return plan_value(term, col.name, col.type);
        }
        auto tuple = json::term_from_tuple_string(get<AutoString8>(literal->value), col.type);
        if (!tuple) {
            return fail(move(tuple.error()));
        }
        assert_true(is_constant(*tuple), "the plan cannot refer to a term made here");
        return plan_value(*tuple, col.name, col.type);
    }

    Expected<InsertPlan, AutoString8> plan_insert(const Insert::NamesValues& written, const schema::Table& tbl) {
        if (Optional<AutoString8> error = column_list_error(tbl, written.names, written.values.length)) {
            return fail(move(*error));
        }
        InsertPlan plan{.columns = {}, .writes_clustering_row = writes_clustering_row(tbl, written.names)};
        reserve(plan.columns, written.names.length);
        for (U64 i = 0; i < written.names.length; i++) {
            U64                   ci  = *schema::find_column(tbl, written.names[i].identifier);
            const schema::Column& col = tbl.cols[ci];
            if (Optional<AutoString8> error = type_hint_error(outer_type_hint_basic(written.values[i]), col)) {
                return fail(move(*error));
            }
            auto value = plan_inserted(written.values[i], col);
            if (!value) {
                return fail(move(value.error()));
            }
            push_back(plan.columns, InsertPlan::Column{.col_idx = ci, .value = move(*value)});
        }
        if (Optional<AutoString8> error = missing_key_error(tbl, written.names)) {
            return fail(move(*error));
        }
        return plan;
    }

    // ========================================================================
    // binding
    // ========================================================================
    Optional<AutoString8> key_length_error(U64 length, U64 stored_limit) {
        if (length <= stored_limit) {
            return {};
        }
        return "Key length of "_as + plexdb::to_str(length) + " is longer than maximum of " + plexdb::to_str(length > io::MAX_CQL_KEY_VALUE_BYTES ? io::MAX_CQL_KEY_VALUE_BYTES : stored_limit);
    }

    static U64 text_or_blob_length(const ColumnValue& value) {
        if (type_matches_tag<AutoString8>(value)) {
            return get<AutoString8>(value).length;
        }
        return type_matches_tag<Blob>(value) ? get<Blob>(value).value.length : 0;
    }

    static Optional<AutoString8> inserted_key_error(const schema::Table& tbl, const schema::Column& col, const ColumnValue& value) {
        if (Optional<AutoString8> error = key_value_error(col, value)) {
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

    Expected<InsertedValues, AutoString8> bind_insert(const InsertPlan& plan, const schema::Table& tbl, const EvalContext& ctx) {
        InsertedValues values;
        resize(values, tbl.cols.length);
        for (const InsertPlan::Column& column : plan.columns) {
            const schema::Column& col    = tbl.cols[column.col_idx];
            const bool            is_key = col.key_kind != schema::KeyKind::None;
            auto                  value  = bind_value(column.value, ctx);
            if (!value) {
                return fail(move(value.error()));
            }
            if (is_key && !*value) {
                return fail("Invalid unset value for column "_as + col.name);
            }
            if (is_key) {
                if (Optional<AutoString8> error = inserted_key_error(tbl, col, **value)) {
                    return fail(move(*error));
                }
            }
            values[column.col_idx] = move(*value);
        }
        return values;
    }

    Expected<InsertedJson, AutoString8> bind_insert_json(const Insert::JsonClause& clause, const schema::Table& tbl, const EvalContext& ctx) {
        Optional<ColumnValue> text = io::resolve_evaluated(evaluate(clause.value, ctx), type::create_basic(type::Basic::text), ctx);
        if (!text || !type_matches_tag<AutoString8>(*text)) {
            return fail("Got null for INSERT JSON values"_as);
        }
        auto columns = json::parse_inserted_object(get<AutoString8>(*text), tbl, clause.default_ == Insert::JsonClause::Default::NUL);
        if (!columns) {
            return fail(move(columns.error()));
        }
        auto plan = plan_insert(*columns, tbl);
        if (!plan) {
            return fail(move(plan.error()));
        }
        auto values = bind_insert(*plan, tbl, ctx);
        if (!values) {
            return fail(move(values.error()));
        }
        return InsertedJson{.values = move(*values), .writes_clustering_row = plan->writes_clustering_row};
    }
}
