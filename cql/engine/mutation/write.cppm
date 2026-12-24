module;
#include <coroutine>

export module cql.engine.mutation.write;

import plexdb.base;
import plexdb.coroutine;
import plexdb.expected;
import plexdb.pager;
import plexdb.tagged_union;

import cql.engine.execute.evaluator;
import cql.engine.mutation.using_parameters;
import cql.engine.plan.mutation_plan;
import cql.engine.result;
import cql.engine.schema;
import cql.engine.storage.partition;
import cql.language.statements;

using namespace plexdb;

export namespace cql::engine {
    // one INSERT, UPDATE or DELETE, checked against the schema and ready to apply. Leaves out its IF
    // clause
    struct PlannedWrite {
        String8                                            keyspace;
        schema::Table*                                     table;
        CellStamp                                          stamp;
        TaggedUnion<PartitionWrite, planner::MutationPlan> change; // an INSERT writes one partition
    };

    using WriteResult = Expected<PlannedWrite, Failure>;

    // `params` is the USING clause in effect, which a batch may supply
    WriteResult plan_write(
        const schema::Schema& schema, pager::ReadHandle tx, const EvalContext& ctx, WriteTime time,
        String8 session_keyspace, const UsingParameters& params, const Insert& stmt
    );
    WriteResult plan_write(
        const schema::Schema& schema, pager::ReadHandle tx, const EvalContext& ctx, WriteTime time,
        String8 session_keyspace, const UsingParameters& params, const Update& stmt
    );
    WriteResult plan_write(
        const schema::Schema& schema, pager::ReadHandle tx, const EvalContext& ctx, WriteTime time,
        String8 session_keyspace, const UsingParameters& params, const Delete& stmt
    );

    // the error the stored row gives a change that needs an element it does not hold, or empty
    // @note a failed write may leave some of its rows written, for the caller to abort
    coroutine::Task<Optional<Failure>> apply_write(pager::WriteHandle tx, const PlannedWrite& write);

    // what makes the INSERT fail whatever its bound values
    Optional<Failure> insert_prepare_failure(const schema::Schema& schema, const Insert& stmt, String8 session_keyspace);
}
