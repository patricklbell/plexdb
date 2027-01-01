module;
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.statement_plan;

import plexdb.dynamic.tagged_union;

import cql.engine.execute.name_resolution;

namespace cql::engine {
    using PlanResult = Expected<StatementPlan, Failure>;

    static PlanResult plan_select(const schema::Schema& schema, const Select& stmt, String8 session_keyspace) {
        ResolvedTable resolved = resolve_table(schema, stmt.from, session_keyspace, Access::Read);
        if (resolved.failure) {
            return Unexpected<Failure>{move(*resolved.failure)};
        }
        auto plan = planner::plan_select(stmt, *resolved.keyspace, *resolved.table);
        if (!plan) {
            return fail(move(plan.error()));
        }
        return StatementPlan{.schema_version = schema.version, .value = move(*plan)};
    }

    static PlanResult plan_batch(const schema::Schema& schema, const Batch& stmt, String8 session_keyspace) {
        DynamicArray<WritePlan> writes;
        reserve(writes, stmt.statements.length);
        for (const auto& statement : stmt.statements) {
            auto plan = visit(statement.value, [&](const auto& s) {
                return plan_write(schema, s, session_keyspace);
            });
            if (!plan) {
                return Unexpected<Failure>{move(plan.error())};
            }
            push_back(writes, move(*plan));
        }
        return StatementPlan{.schema_version = schema.version, .value = move(writes)};
    }

    PlanResult plan_statement(const schema::Schema& schema, const Statement& statement, String8 session_keyspace) {
        ZoneScopedN("engine::plan");
        return visit(statement.value, [&]<typename T>(const T& stmt) -> PlanResult {
            if constexpr (SameAs<T, Select>) {
                return plan_select(schema, stmt, session_keyspace);
            } else if constexpr (SameAs<T, Batch>) {
                return plan_batch(schema, stmt, session_keyspace);
            } else if constexpr (SameAs<T, Insert> || SameAs<T, Update> || SameAs<T, Delete>) {
                auto plan = plan_write(schema, stmt, session_keyspace);
                if (!plan) {
                    return Unexpected<Failure>{move(plan.error())};
                }
                return StatementPlan{.schema_version = schema.version, .value = move(*plan)};
            } else {
                return StatementPlan{.schema_version = schema.version, .value = NoPlan{}};
            }
        });
    }
}
