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

// ============================================================================
// engine
//   execute runs a statement in the transaction its access class needs:
//     session (USE)                   no transaction
//     read (SELECT)                   read transaction at the durable snapshot
//     write (INSERT/UPDATE/DELETE)    write transaction
//     schema change (DDL)             write transaction; publishes the next schema version
//
//   database          the pager and the schema versions committed in it
//   result, row_sink  what a statement returns; SELECT rows go to the sink
//   execute/          one executor per statement kind, and the planner they share
//   schema/           the schema, name resolution and the system tables built from it
//   storage/          key encoding, row records, B-tree iteration and indexes
//   language/         statements, value types and expression evaluation, shared with the
//                     parser and the native protocol
// ============================================================================
export namespace cql::engine {
    // Runs `statement` in the transaction its access class needs. `keyspace` resolves unqualified
    // names; USE does not change it but returns the new keyspace in KeyspaceSet.
    coroutine::Task<ExecutionResult> execute(Database& database, const Statement& statement, String8 keyspace, RowSink sink);
}
