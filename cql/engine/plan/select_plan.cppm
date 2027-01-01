export module cql.engine.plan.select_plan;

export import cql.engine.plan.row_locator;
export import cql.engine.plan.selection;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;

import cql.engine.execute.evaluator;
import cql.engine.schema;
import cql.language.statements;

using namespace plexdb;

export namespace cql::planner {
    struct SelectPlan {
        const Select*           statement;
        const schema::Keyspace* keyspace;
        schema::Table*          table;
        RowPlan                 rows;
        bool                    reverse_clustering = false;
        // GROUP BY's primary key prefix: rows with equal values in these columns form one group
        DynamicArray<U64> group_by = {};
        // empty when dependent on bound values
        Optional<ProjectionPlan> projection = {};
    };

    Expected<SelectPlan, AutoString8> plan_select(const Select& stmt, const schema::Keyspace& keyspace, schema::Table& tbl);

    // bound SELECT
    struct BoundSelect {
        DynamicArray<ValueTuples> values; // by relation
        engine::RowLocator        locator;
        ProjectionPlan            projection          = {}; // when the plan has none
        U64                       limit               = MAX_U64;
        U64                       per_partition_limit = MAX_U64;
    };

    Expected<BoundSelect, AutoString8> bind_select(const SelectPlan& plan, const EvalContext& ctx);
}
