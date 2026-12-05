module;
#include <coroutine>

export module cql.engine;

export import cql.engine.database;
export import cql.engine.result;
export import cql.engine.row_sink;
export import cql.engine.schema;
export import cql.engine.schema.types;
export import cql.engine.language.statements;
export import cql.engine.language.types;

import plexdb.base;
import plexdb.coroutine;

using namespace plexdb;

export namespace cql::engine {
    // `keyspace` resolves unqualified names. USE returns the new keyspace in KeyspaceSet.
    coroutine::Task<ExecutionResult> execute(Database& database, const Statement& statement, String8 keyspace, RowSink sink);
}
