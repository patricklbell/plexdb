module;
#include <coroutine>

export module cql.engine.mutation.write;

import plexdb.base;
import plexdb.coroutine;
import plexdb.expected;
import plexdb.pager;
import plexdb.tagged_union;

import cql.engine.execute.evaluator;
import cql.engine.mutation.conditions;
import cql.engine.mutation.using_parameters;
import cql.engine.plan.insert_plan;
import cql.engine.plan.mutation_plan;
import cql.engine.result;
import cql.engine.schema;
import cql.engine.storage.partition;
import cql.language.statements;

using namespace plexdb;

export namespace cql::engine {
    // unbound INSERT, UPDATE or DELETE
    struct WritePlan {
        const schema::Keyspace* keyspace;
        schema::Table*          table;
        const UsingParameters*  using_parameters;
        S64                     default_ttl_ms; // without USING TTL
        // @note INSERT JSON columns are known once its text is bound
        TaggedUnion<planner::InsertPlan, const Insert::JsonClause*, planner::MutationPlan> change;
        Optional<CheckPlan>                                                                check; // IF clause
    };

    bool is_conditional(const WritePlan& plan);

    Expected<WritePlan, Failure> plan_write(const schema::Schema& schema, const Insert& stmt, String8 session_keyspace);
    Expected<WritePlan, Failure> plan_write(const schema::Schema& schema, const Update& stmt, String8 session_keyspace);
    Expected<WritePlan, Failure> plan_write(const schema::Schema& schema, const Delete& stmt, String8 session_keyspace);

    // bound write, without its IF clause
    struct BoundWrite {
        String8                                             keyspace;
        schema::Table*                                      table;
        CellStamp                                           stamp;
        TaggedUnion<PartitionWrite, planner::BoundMutation> change; // INSERT writes one partition
    };

    // `batch_timestamp_us`: USING TIMESTAMP of the batch
    Expected<BoundWrite, Failure> bind_write(
        const WritePlan& plan, const EvalContext& ctx, WriteTime time, Optional<S64> batch_timestamp_us = {}
    );

    // Reads the pages in which apply_write() will look for the write's partitions and rows. Does
    // nothing when its values do not bind.
    coroutine::Task<void> preload_write(pager::ReadHandle tx, const WritePlan& plan, EvalContext ctx);

    // the error the stored row gives a change that needs an element it does not hold, or empty
    // @note a failed write may leave some of its rows written, for the caller to abort
    coroutine::Task<Optional<Failure>> apply_write(pager::WriteHandle tx, const BoundWrite& write);
}
