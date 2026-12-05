module;
#include <coroutine>

export module cql.engine.execute.select;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

import cql.engine.database;
import cql.engine.row_sink;
import cql.engine.language.evaluator;
import cql.engine.result;
import cql.engine.schema;
import cql.engine.language.statements;

using namespace plexdb;

export namespace cql::engine {
    // Runs a SELECT, delivering its rows to `sink` within the read transaction `tx`.
    coroutine::Task<ExecutionResult> execute_select(const LocalNode& node, schema::Schema& schema, pager::ReadHandle tx, const Select& stmt, EvalContext ctx, String8 current_keyspace, RowSink sink);
}
