module;
#include <coroutine>

export module cql.engine;

export import cql.engine.database;
export import cql.engine.result;
export import cql.engine.row_sink;

import cql.language.statements;

import plexdb.base;
import plexdb.coroutine;

using namespace plexdb;

export namespace cql::engine {
    struct RequestOptions {
        // The client's write timestamp, in microseconds; the server's clock when empty.
        Optional<S64> timestamp_us;
    };

    // `keyspace` resolves unqualified names. USE returns the new keyspace in KeyspaceSet.
    coroutine::Task<ExecutionResult> execute(Database& database, const Statement& statement, String8 keyspace, RowSink sink, RequestOptions options = {});
}
