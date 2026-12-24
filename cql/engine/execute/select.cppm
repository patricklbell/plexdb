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
import cql.engine.result;
import cql.engine.schema;
import cql.engine.tracing;
import cql.language.statements;

using namespace plexdb;

export namespace cql::engine {
    // what a SELECT's ROWS results describe: the table and the result columns
    struct ResultMetadata {
        AutoString8                keyspace;
        AutoString8                table;
        DynamicArray<ResultColumn> columns;
    };

    // the metadata of a SELECT's results; empty when it cannot be known without running the
    // statement, as when its selection needs bind values
    Optional<ResultMetadata> describe_select(const schema::Schema& schema, const Select& stmt, String8 current_keyspace);

    // runs a SELECT, delivering one page of its rows to `sink` within the read transaction `tx`
    coroutine::Task<ExecutionResult> execute_select(
        const LocalNode& node, const RecentTraces& traces, const schema::Schema& schema, pager::ReadHandle tx,
        const Select& stmt, EvalContext ctx, String8 current_keyspace, RowSink sink, PageRequest page = {}
    );
}
