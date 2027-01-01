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

// WHERE relations and their bound values
export namespace cql::planner {
    // limit on rows named by primary key IN lists
    constexpr U64 MAX_IN_COMBINATIONS = 100'000;

    // target of a comparison
    struct Compared {
        AutoString8           name; // e.g. `c` or `key(m)`
        type::Type            type;
        const schema::Column* col = nullptr; // whole columns only
    };

    // one value per target
    using ValueTuple = DynamicArray<ColumnValue>;
    // tuples of an IN, otherwise one
    using ValueTuples = DynamicArray<ValueTuple>;

    struct PlannedRelation {
        const WhereClause::Relation* relation;
        Operator                     op;
        // table column indices, in relation order
        DynamicArray<U64>      columns;
        DynamicArray<Compared> compared;
        // set when constant
        Optional<ValueTuples> constant;
    };

    // @precondition `where` passes `where_error`
    // fails on constants of the wrong type
    Expected<DynamicArray<PlannedRelation>, AutoString8> plan_relations(const WhereClause& where, const schema::Table& tbl);

    // values by relation, or why they cannot be compared
    Expected<DynamicArray<ValueTuples>, AutoString8> bind_relations(
        const DynamicArray<PlannedRelation>& relations, const schema::Table& tbl, const EvalContext& ctx
    );

    // `row` holds one value per table column
    bool passes(const PlannedRelation& relation, const ValueTuples& values, const schema::Table& tbl, TArrayView<const ColumnValue> row);
}
