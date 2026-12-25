module;
#include <coroutine>

export module cql.engine.execute.describe;

import plexdb.base;
import plexdb.coroutine;
import plexdb.pager;

import cql.engine.database;
import cql.engine.result;
import cql.engine.row_sink;
import cql.engine.schema;
import cql.language.statements;

using namespace plexdb;

export namespace cql::engine {
    // runs a DESCRIBE, which gives the CQL that creates what it names again
    // @note paging does not apply: every row is sent at once
    coroutine::Task<ExecutionResult> execute_describe(
        const LocalNode& node, const schema::Schema& schema, pager::ReadHandle tx, const Describe& stmt, String8 session_keyspace,
        RowSink sink
    );
}
