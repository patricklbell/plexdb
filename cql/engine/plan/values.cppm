export module cql.engine.plan.values;

import plexdb.base;
import plexdb.expected;

import cql.column_types;
import cql.engine.execute.evaluator;
import cql.engine.schema;
import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::planner {
    // `value` as a value of `type`, or why it is not one. `name` is what takes the value: a column,
    // or a part of one such as `key(m)`.
    Expected<ColumnValue, AutoString8> resolve_value(const Evaluated& value, String8 name, const type::Type& type, const EvalContext& ctx);

    // Why a value with the type hint `hint` cannot be assigned to `col`, or empty.
    Optional<AutoString8> type_hint_error(Optional<type::Basic> hint, const schema::Column& col);

    // The error for giving key column `col` a value that Cassandra lets no key column hold: null or
    // empty.
    Optional<AutoString8> key_value_error(const schema::Column& col, const ColumnValue& value);
}
