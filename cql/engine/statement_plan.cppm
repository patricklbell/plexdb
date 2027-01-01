export module cql.engine.statement_plan;

export import cql.engine.mutation.write;
export import cql.engine.plan.select_plan;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;
import plexdb.tagged_union;

import cql.engine.result;
import cql.engine.schema;
import cql.language.statements;

using namespace plexdb;

export namespace cql::engine {
    // runs from its text, e.g. a schema change
    struct NoPlan {};

    // the part of execution independent of bound values
    // @note refers to the statement and to the schema of `schema_version`, as do all nested plans
    struct StatementPlan {
        U64                                                                          schema_version;
        TaggedUnion<NoPlan, planner::SelectPlan, WritePlan, DynamicArray<WritePlan>> value; // one per write of a BATCH
    };

    Expected<StatementPlan, Failure> plan_statement(const schema::Schema& schema, const Statement& statement, String8 session_keyspace);
}
