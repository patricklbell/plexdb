module;
#include <coroutine>

export module cql.engine;

export import cql.engine.database;
export import cql.engine.result;
export import cql.engine.row_sink;
export import cql.engine.schema;
export import cql.engine.schema.types;
export import cql.engine.statements;
export import cql.engine.types;

import plexdb.base;
import plexdb.coroutine;

using namespace plexdb;

// ============================================================================
// engine
//   Runs one statement in the transaction its kind needs:
//     session (USE)          no transaction        engine.cpp
//     read (SELECT)          read transaction      select
//     write (DML, BATCH)     shared write          mutation
//     exclusive (DDL)        exclusive write       ddl; publishes the next schema version
// ============================================================================
export namespace cql::engine {
    // Runs `statement` in the transaction its access class needs. `keyspace` resolves unqualified
    // names; USE does not change it but returns the new keyspace in KeyspaceSet.
    coroutine::Task<ExecutionResult> execute(Database& database, const Statement& statement, String8 keyspace, RowSink sink);
}
