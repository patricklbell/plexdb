module;
#include <coroutine>

export module cql.engine.mutation;

import plexdb.base;
import plexdb.coroutine;
import plexdb.pager;

import cql.engine.execute.evaluator;
import cql.engine.result;
import cql.engine.row_sink;
import cql.engine.schema;
import cql.language.statements;

using namespace plexdb;

export namespace cql::engine {
    // @note after a Failure some rows may already be written, the caller must abort `tx`
    coroutine::Task<ExecutionResult> execute_mutation(
        const schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time,
        String8 session_keyspace, RowSink sink, const Insert& stmt
    );
    coroutine::Task<ExecutionResult> execute_mutation(
        const schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time,
        String8 session_keyspace, RowSink sink, const Update& stmt
    );
    coroutine::Task<ExecutionResult> execute_mutation(
        const schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time,
        String8 session_keyspace, RowSink sink, const Delete& stmt
    );
    coroutine::Task<ExecutionResult> execute_mutation(
        const schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time,
        String8 session_keyspace, RowSink sink, const Batch& stmt
    );
}
