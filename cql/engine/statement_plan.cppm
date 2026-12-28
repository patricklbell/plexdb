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
    // a statement that runs from its text alone, such as a schema change
    struct NoPlan {};

    // everything about executing a statement that does not depend on the values bound to it
    // @note refers to the statement and to the schema of `schema_version`
    struct StatementPlan {
        U64                                                                          schema_version;
        TaggedUnion<NoPlan, planner::SelectPlan, WritePlan, DynamicArray<WritePlan>> value; // one for each write of a BATCH
    };

    Expected<StatementPlan, Failure> plan_statement(const schema::Schema& schema, const Statement& statement, String8 session_keyspace);
}
