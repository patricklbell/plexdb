module;
#include <coroutine>

export module cql.engine.mutation.conditional;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.expected;
import plexdb.pager;

import cql.engine.execute.evaluator;
import cql.engine.mutation.conditions;
import cql.engine.mutation.using_parameters;
import cql.engine.mutation.write;
import cql.engine.result;
import cql.engine.row_sink;
import cql.engine.schema;
import cql.language.statements;

using namespace plexdb;

export namespace cql::engine {
    bool is_conditional(const Insert& stmt);
    bool is_conditional(const Update& stmt);
    bool is_conditional(const Delete& stmt);

    // the CQL row a conditional write checks
    struct CheckedRow {
        DynamicArray<U8> pk;
        // Empty for a static row and for a table without clustering keys
        DynamicArray<U8> ck;
        // the partition's static row, for a write to static columns only
        bool is_static;
    };

    struct ConditionalWrite {
        PlannedWrite       write;
        CheckedRow         row;
        Optional<RowCheck> check; // empty for an unconditional statement of a conditional batch
    };

    using ConditionalResult = Expected<ConditionalWrite, Failure>;

    ConditionalResult plan_conditional(
        const schema::Schema& schema, pager::ReadHandle tx, const EvalContext& ctx, WriteTime time,
        String8 session_keyspace, const UsingParameters& params, const Insert& stmt
    );
    ConditionalResult plan_conditional(
        const schema::Schema& schema, pager::ReadHandle tx, const EvalContext& ctx, WriteTime time,
        String8 session_keyspace, const UsingParameters& params, const Update& stmt
    );
    ConditionalResult plan_conditional(
        const schema::Schema& schema, pager::ReadHandle tx, const EvalContext& ctx, WriteTime time,
        String8 session_keyspace, const UsingParameters& params, const Delete& stmt
    );

    enum class ConditionalForm : U8 {
        Statement,
        Batch, // also reports the primary key of each row that failed its check
    };

    // applies all writes if every check holds, otherwise none, and reports `[applied]` as rows
    // @note no other write may run between the checks and the writes
    coroutine::Task<ExecutionResult> execute_conditional(
        pager::WriteHandle tx, RowSink sink, S64 now_ms, ConditionalForm form,
        const DynamicArray<ConditionalWrite>& writes
    );
}
