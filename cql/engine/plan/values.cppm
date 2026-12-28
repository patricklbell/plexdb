export module cql.engine.plan.values;

import plexdb.base;
import plexdb.expected;
import plexdb.tagged_union;

import cql.column_types;
import cql.engine.execute.evaluator;
import cql.engine.schema;
import cql.language.statements;
import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::planner {
    // a value a statement gives a column or a part of one, before the request's values are known
    struct PlannedValue {
        AutoString8 name; // of what takes the value, such as `m` or `key(m)`
        type::Type  type;
        // a constant, or the statement's own term when its value may differ between requests
        TaggedUnion<ColumnValue, const Term*, const TermWithIdentifiers*> source;
    };

    // fails on a constant that `type` cannot hold
    // @note the plan refers to `term`
    Expected<PlannedValue, AutoString8> plan_value(const Term& term, AutoString8 name, type::Type type);
    Expected<PlannedValue, AutoString8> plan_value(const TermWithIdentifiers& term, AutoString8 name, type::Type type);

    // empty when the request leaves the value unset
    Expected<Optional<ColumnValue>, AutoString8> bind_value(const PlannedValue& value, const EvalContext& ctx);

    // a LIMIT or USING parameter; empty when it is absent or left unset
    Expected<Optional<S64>, AutoString8> bind_integer(const TaggedUnion<S64, BindMarker>& value, String8 name, const EvalContext& ctx);

    // `name` is what takes the value, a column or a part of one such as `key(m)`
    Expected<ColumnValue, AutoString8> resolve_value(const Evaluated& value, String8 name, const type::Type& type, const EvalContext& ctx);

    // why a value with the type hint `hint` cannot be assigned to `col`, or empty
    Optional<AutoString8> type_hint_error(Optional<type::Basic> hint, const schema::Column& col);

    // key columns cannot be null or empty
    Optional<AutoString8> key_value_error(const schema::Column& col, const ColumnValue& value);
}
