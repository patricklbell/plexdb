export module cql.engine.plan.relations;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;

import cql.column_types;
import cql.engine.execute.evaluator;
import cql.engine.schema;
import cql.language.statements;
import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

// the relations of a WHERE clause: what each compares, and its values once a request gives them
export namespace cql::planner {
    // rows a statement may name by the IN lists of its primary key columns
    constexpr U64 MAX_IN_COMBINATIONS = 100'000;

    // what a value of a relation is compared with
    struct Compared {
        AutoString8           name; // such as `c` or `key(m)`
        type::Type            type;
        const schema::Column* col = nullptr; // when it is a whole column
    };

    // one value for each thing compared
    using ValueTuple = DynamicArray<ColumnValue>;
    // the tuples an IN lists, one for any other operator
    using ValueTuples = DynamicArray<ValueTuple>;

    // @note refers to the statement and the schema it was planned from
    struct PlannedRelation {
        const WhereClause::Relation* relation;
        Operator                     op;
        // in the table, in the order the relation names them
        DynamicArray<U64>      columns;
        DynamicArray<Compared> compared;
        // the values, when they are the same in every request
        Optional<ValueTuples> constant;
    };

    // `where` passes `where_error`. Fails on constants a column cannot be compared with
    Expected<DynamicArray<PlannedRelation>, AutoString8> plan_relations(const WhereClause& where, const schema::Table& tbl);

    // each relation's values, or why the request's values cannot be compared
    Expected<DynamicArray<ValueTuples>, AutoString8> bind_relations(
        const DynamicArray<PlannedRelation>& relations, const schema::Table& tbl, const EvalContext& ctx
    );

    // whether a row passes `relation`. `row` holds one value per table column
    bool passes(const PlannedRelation& relation, const ValueTuples& values, const schema::Table& tbl, TArrayView<const ColumnValue> row);
}
