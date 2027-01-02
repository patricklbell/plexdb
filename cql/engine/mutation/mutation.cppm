module;
#include <coroutine>

export module cql.engine.mutation;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.expected;
import plexdb.pager;

import cql.engine.execute.evaluator;
import cql.engine.mutation.conditional;
import cql.engine.mutation.using_parameters;
import cql.engine.mutation.write;
import cql.engine.result;
import cql.engine.row_sink;
import cql.language.statements;

using namespace plexdb;

export namespace cql::engine {
    struct BatchedWrite {
        const WritePlan*       plan;
        TArrayView<const Term> values; // by marker index
    };

    // The writes of a statement or batch, bound to their values. They take effect together.
    struct BoundWrites {
        DynamicArray<BoundWrite>       writes;
        DynamicArray<ConditionalWrite> checked; // the same writes with their checks, empty when none has one
        ConditionalForm                form = ConditionalForm::Statement;
    };

    Expected<BoundWrites, Failure> bind_statement(const WritePlan& plan, const EvalContext& ctx, WriteTime time);
    // `params`: USING clause of the batch, values from `ctx`
    Expected<BoundWrites, Failure> bind_batch(
        Batch::Kind kind, const UsingParameters& params, const DynamicArray<BatchedWrite>& batched, const EvalContext& ctx, WriteTime time
    );

    // reads the pages in which apply_writes() will look for the writes' partitions and rows
    coroutine::Task<void> preload_writes(pager::ReadHandle tx, const BoundWrites& bound);

    // Cells expired at `now_ms` are treated as gone.
    // @note the caller must abort `tx` on Failure: rows may be written
    coroutine::Task<ExecutionResult> apply_writes(pager::WriteHandle tx, BoundWrites& bound, S64 now_ms, RowSink sink);
}
