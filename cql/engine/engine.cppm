module;
#include <coroutine>

export module cql.engine;

export import cql.engine.catalog;
export import cql.engine.it;
export import cql.engine.prepared;
export import cql.engine.result;
export import cql.engine.schema;
export import cql.engine.schema.types;
export import cql.engine.system_schema;
export import cql.engine.types;
export import cql.engine.virtual_table;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;

import cql.engine.statements;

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
    // `keyspace` resolves unqualified names. A successful USE returns KeyspaceSet; the caller
    // decides what the session keyspace becomes.
    coroutine::Task<ExecutionResult> execute(ShardStorage& shard, Catalog& catalog, const Statement& statement, String8 keyspace, RowSink sink);
    coroutine::Task<ExecutionResult> execute(ShardStorage& shard, Catalog& catalog, Statement& statement, DynamicArray<Term>&& bound_values, String8 keyspace, RowSink sink);
    // A prepared statement resolves unqualified names against the keyspace it was prepared in.
    coroutine::Task<ExecutionResult> execute(ShardStorage& shard, Catalog& catalog, U64 prepared_id, DynamicArray<Term>&& bound_values, RowSink sink);
}
