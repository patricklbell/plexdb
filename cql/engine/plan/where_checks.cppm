export module cql.engine.plan.where_checks;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.engine.execute.evaluator;
import cql.engine.schema;
import cql.language.statements;

using namespace plexdb;

// What makes a WHERE clause invalid whatever rows it selects: an unknown column, a value its column
// cannot hold, an operator its column does not take, or restrictions that contradict each other.
export namespace cql::planner {
    Optional<AutoString8> select_where_error(const Select& stmt, const schema::Table& tbl, const EvalContext& ctx);
    // For UPDATE and DELETE, whose WHERE restricts only primary key columns.
    Optional<AutoString8> mutation_where_error(const WhereClause& where, const schema::Table& tbl, const EvalContext& ctx);

    // The position of column `name` among the key columns `key`.
    Optional<U64> key_position(const schema::Table& tbl, const DynamicArray<U64>& key, String8 name);
}
