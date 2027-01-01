module;
#include <coroutine>

export module cql.engine.mutation;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

import cql.engine.execute.evaluator;
import cql.engine.mutation.using_parameters;
import cql.engine.mutation.write;
import cql.engine.result;
import cql.engine.row_sink;
import cql.language.statements;

using namespace plexdb;

// @note the caller must abort `tx` on Failure: rows may be written
export namespace cql::engine {
    coroutine::Task<ExecutionResult> execute_write(
        pager::WriteHandle tx, const WritePlan& plan, const EvalContext& ctx, WriteTime time, RowSink sink
    );

    struct BatchedWrite {
        const WritePlan*       plan;
        TArrayView<const Term> values; // by marker index
    };

    // `params`: USING clause of the batch, values from `ctx`
    coroutine::Task<ExecutionResult> execute_batch(
        pager::WriteHandle tx, Batch::Kind kind, const UsingParameters& params, const DynamicArray<BatchedWrite>& batched,
        const EvalContext& ctx, WriteTime time, RowSink sink
    );
}
