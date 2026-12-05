module;
#include <coroutine>

export module cql.engine.execute.mutation;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

import cql.engine.language.evaluator;
import cql.engine.result;
import cql.engine.schema;
import cql.engine.language.statements;

using namespace plexdb;

export namespace cql::engine {
    // INSERT, UPDATE, DELETE and BATCH, inside the write transaction `tx`. `current_keyspace`
    // resolves unqualified table names.
    coroutine::Task<ExecutionResult> execute_mutation(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, String8 current_keyspace, const Insert& stmt);

    coroutine::Task<ExecutionResult> execute_mutation(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, String8 current_keyspace, const Update& stmt);

    coroutine::Task<ExecutionResult> execute_mutation(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, String8 current_keyspace, const Delete& stmt);

    coroutine::Task<ExecutionResult> execute_mutation(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, String8 current_keyspace, const Batch& stmt);
}
