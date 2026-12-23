module;
#include <coroutine>

export module cql.engine.execute.mutation;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

import cql.engine.execute.evaluator;
import cql.engine.result;
import cql.engine.row_sink;
import cql.engine.schema;
import cql.language.statements;

using namespace plexdb;

export namespace cql::engine {
    // INSERT, UPDATE, DELETE and BATCH, inside the write transaction `tx`. `current_keyspace`
    // resolves unqualified table names. A conditional statement reports its outcome as rows into
    // `sink`: `[applied]`, then the values it checked when it did not apply.
    coroutine::Task<ExecutionResult> execute_mutation(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 current_keyspace, RowSink sink, const Insert& stmt);
    // What makes the INSERT fail whatever its bound values, checked when it is prepared.
    Optional<Failure> insert_prepare_failure(const schema::Schema& schema, const Insert& stmt, String8 current_keyspace);

    coroutine::Task<ExecutionResult> execute_mutation(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 current_keyspace, RowSink sink, const Update& stmt);

    coroutine::Task<ExecutionResult> execute_mutation(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 current_keyspace, RowSink sink, const Delete& stmt);

    coroutine::Task<ExecutionResult> execute_mutation(schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 current_keyspace, RowSink sink, const Batch& stmt);
}
