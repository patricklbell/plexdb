export module cql.engine.plan.select_plan;

export import cql.engine.plan.selection;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;

import cql.engine.execute.evaluator;
import cql.engine.schema;
import cql.engine.storage.locator;
import cql.language.statements;

using namespace plexdb;

export namespace cql::planner {
    // Reads the rows `locator` finds that pass every one of `predicates`.
    struct SelectPlan {
        engine::RowLocator                  locator;
        DynamicArray<WhereClause::Relation> predicates;
        ProjectionPlan                      projection;
        // GROUP BY's primary key prefix: rows with equal values in these columns form one group.
        DynamicArray<U64> group_by;
    };

    Expected<SelectPlan, AutoString8> plan_select(const Select& stmt, const schema::Table& tbl, const EvalContext& ctx);
}
