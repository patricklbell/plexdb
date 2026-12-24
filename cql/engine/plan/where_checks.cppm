export module cql.engine.plan.where_checks;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.engine.execute.evaluator;
import cql.engine.schema;
import cql.language.statements;

using namespace plexdb;

// what makes a WHERE clause invalid whatever rows it selects: an unknown column, a value its column
// cannot hold, an operator its column does not take, or restrictions that contradict each other
export namespace cql::planner {
    // rows a statement may name by the IN lists of its primary key columns
    constexpr U64 MAX_IN_COMBINATIONS = 100'000;

    Optional<AutoString8> select_where_error(const Select& stmt, const schema::Table& tbl, const EvalContext& ctx);
    // for UPDATE and DELETE, whose WHERE restricts only primary key columns
    Optional<AutoString8> mutation_where_error(const WhereClause& where, const schema::Table& tbl, const EvalContext& ctx);

    // the position of column `name` among the key columns `key`
    Optional<U64> key_position(const schema::Table& tbl, const DynamicArray<U64>& key, String8 name);
}
