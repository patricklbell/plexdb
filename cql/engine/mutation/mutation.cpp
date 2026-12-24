module;
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.mutation;

import plexdb.dynamic.containers;
import plexdb.expected;
import plexdb.tagged_union;

import cql.engine.mutation.batch_size;
import cql.engine.mutation.conditional;
import cql.engine.mutation.using_parameters;
import cql.engine.mutation.write;

namespace cql::engine {
    // ========================================================================
    // single statements
    // ========================================================================
    template<typename Statement>
    static coroutine::Task<ExecutionResult> execute_statement(const schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 session_keyspace, RowSink sink, const Statement& stmt) {
        if (is_conditional(stmt)) {
            auto planned = plan_conditional(schema, tx, ctx, time, session_keyspace, stmt.using_parameters, stmt);
            if (!planned) {
                co_return move(planned.error());
            }
            DynamicArray<ConditionalWrite> writes;
            push_back(writes, move(*planned));
            co_return co_await execute_conditional(tx, sink, time.now_ms, ConditionalForm::Statement, writes);
        }
        auto planned = plan_write(schema, tx, ctx, time, session_keyspace, stmt.using_parameters, stmt);
        if (!planned) {
            co_return move(planned.error());
        }
        if (Optional<Failure> failure = co_await apply_write(tx, *planned)) {
            co_return move(*failure);
        }
        co_return Done{};
    }

    coroutine::Task<ExecutionResult> execute_mutation(const schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 session_keyspace, RowSink sink, const Insert& stmt) {
        return execute_statement(schema, tx, ctx, time, session_keyspace, sink, stmt);
    }

    coroutine::Task<ExecutionResult> execute_mutation(const schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 session_keyspace, RowSink sink, const Update& stmt) {
        return execute_statement(schema, tx, ctx, time, session_keyspace, sink, stmt);
    }

    coroutine::Task<ExecutionResult> execute_mutation(const schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 session_keyspace, RowSink sink, const Delete& stmt) {
        return execute_statement(schema, tx, ctx, time, session_keyspace, sink, stmt);
    }

    // ========================================================================
    // batches
    // ========================================================================
    // The batch's own USING clause applies to a statement without one.
    template<typename Statement>
    static const UsingParameters& effective_parameters(const Batch& batch, const Statement& stmt) {
        return stmt.using_parameters.length > 0 ? stmt.using_parameters : batch.using_parameters;
    }

    static Optional<Failure> batch_timestamp_failure(const Batch& batch, bool conditional) {
        if (!has_timestamp(batch.using_parameters)) {
            return {};
        }
        for (const auto& statement : batch.statements) {
            bool own_timestamp = visit(statement.value, [](const auto& stmt) {
                return has_timestamp(stmt.using_parameters);
            });
            if (own_timestamp) {
                return invalid(AutoString8("Timestamp must be set either on BATCH or individual statements"));
            }
        }
        if (batch.kind == Batch::Kind::COUNTER) {
            return invalid(AutoString8("Cannot provide custom timestamp for counter BATCH"));
        }
        return conditional ? Optional<Failure>{invalid(AutoString8("Cannot provide custom timestamp for conditional BATCH"))} : Optional<Failure>{};
    }

    // A COUNTER batch holds only counter updates; a LOGGED batch none; no batch both kinds.
    static Optional<Failure> batch_kind_failure(const DynamicArray<PlannedWrite>& writes, Batch::Kind kind) {
        bool any_counter = false;
        bool any_regular = false;
        for (const PlannedWrite& write : writes) {
            bool counter = schema::has_counters(*write.table);
            any_counter  = any_counter || counter;
            any_regular  = any_regular || !counter;
        }
        if (kind == Batch::Kind::COUNTER && any_regular) {
            return invalid(AutoString8("Only counter mutations are allowed in COUNTER batches"));
        }
        if (any_counter && any_regular) {
            return invalid(AutoString8("Counter and non-counter mutations cannot exist in the same batch"));
        }
        if (kind == Batch::Kind::LOGGED && any_counter) {
            return invalid(AutoString8("Cannot include a counter statement in a logged batch"));
        }
        return {};
    }

    // Warns through `sink`, or fails, when the batch passes Cassandra's size limits.
    static Optional<Failure> batch_size_failure(const DynamicArray<PlannedWrite>& writes, RowSink sink) {
        // @note as in Cassandra, a batch of one statement has no limit
        U64 bytes = writes.length > 1 ? batch_bytes(writes) : 0;
        if (bytes > MAX_BATCH_BYTES) {
            return invalid(AutoString8("Batch too large"));
        }
        if (bytes > WARN_BATCH_BYTES) {
            sink.warn(sink.context, batch_size_warning(writes, bytes));
        }
        return {};
    }

    coroutine::Task<ExecutionResult> execute_mutation(const schema::Schema& schema, pager::WriteHandle tx, const EvalContext& ctx, WriteTime time, String8 session_keyspace, RowSink sink, const Batch& stmt) {
        ZoneScopedN("engine::batch");
        bool conditional = false;
        for (const auto& statement : stmt.statements) {
            conditional = conditional || visit(statement.value, [](const auto& s) {
                              return is_conditional(s);
                          });
        }
        if (Optional<Failure> failure = batch_timestamp_failure(stmt, conditional)) {
            co_return move(*failure);
        }
        if (conditional && stmt.kind == Batch::Kind::COUNTER) {
            co_return invalid(AutoString8("Cannot provide conditions on counter BATCH"));
        }

        DynamicArray<PlannedWrite>     writes;
        DynamicArray<ConditionalWrite> conditional_writes;
        for (const auto& statement : stmt.statements) {
            Optional<Failure> failure = visit(statement.value, [&](const auto& s) -> Optional<Failure> {
                if (conditional) {
                    auto planned = plan_conditional(schema, tx, ctx, time, session_keyspace, effective_parameters(stmt, s), s);
                    if (!planned) {
                        return move(planned.error());
                    }
                    push_back(writes, planned->write);
                    push_back(conditional_writes, move(*planned));
                    return {};
                }
                auto planned = plan_write(schema, tx, ctx, time, session_keyspace, effective_parameters(stmt, s), s);
                if (!planned) {
                    return move(planned.error());
                }
                push_back(writes, move(*planned));
                return {};
            });
            if (failure) {
                co_return move(*failure);
            }
        }
        if (Optional<Failure> failure = batch_kind_failure(writes, stmt.kind)) {
            co_return move(*failure);
        }
        if (Optional<Failure> failure = batch_size_failure(writes, sink)) {
            co_return move(*failure);
        }
        if (conditional) {
            co_return co_await execute_conditional(tx, sink, time.now_ms, ConditionalForm::Batch, conditional_writes);
        }
        for (const PlannedWrite& write : writes) {
            if (Optional<Failure> failure = co_await apply_write(tx, write)) {
                co_return move(*failure);
            }
        }
        co_return Done{};
    }
}
