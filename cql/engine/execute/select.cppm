module;
#include <coroutine>

export module cql.engine.execute.select;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

import cql.engine.database;
import cql.engine.row_sink;
import cql.engine.execute.evaluator;
import cql.engine.execute.paging;
import cql.engine.plan.select_plan;
import cql.engine.result;
import cql.engine.schema;
import cql.engine.tracing;

using namespace plexdb;

export namespace cql::engine {
    // what a SELECT's ROWS results describe: the table and the result columns
    struct ResultMetadata {
        AutoString8                keyspace;
        AutoString8                table;
        DynamicArray<ResultColumn> columns;
    };

    // empty when the result columns depend on the request's values
    Optional<ResultMetadata> result_metadata(const planner::SelectPlan& plan);

    // runs a SELECT, delivering one page of its rows to `sink` within the read transaction `tx`
    coroutine::Task<ExecutionResult> execute_select(
        const LocalNode& node, const RecentTraces& traces, const schema::Schema& schema, pager::ReadHandle tx,
        const planner::SelectPlan& plan, EvalContext ctx, RowSink sink, PageRequest page = {}
    );
}
