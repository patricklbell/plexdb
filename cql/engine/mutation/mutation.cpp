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
import cql.engine.schema;

namespace cql::engine {
    Expected<BoundWrites, Failure> bind_statement(const WritePlan& plan, const EvalContext& ctx, WriteTime time) {
        BoundWrites out;
        if (is_conditional(plan)) {
            auto bound = bind_conditional(plan, ctx, time);
            if (!bound) {
                return Unexpected<Failure>{move(bound.error())};
            }
            push_back(out.checked, move(*bound));
            return out;
        }
        auto bound = bind_write(plan, ctx, time);
        if (!bound) {
            return Unexpected<Failure>{move(bound.error())};
        }
        push_back(out.writes, move(*bound));
        return out;
    }

    // ========================================================================
    // batches
    // ========================================================================
    static Optional<Failure> batch_parameters_failure(
        Batch::Kind kind, const UsingParameters& params, const DynamicArray<BatchedWrite>& batched, bool conditional
    ) {
        for (const UpdateParameter& parameter : params) {
            if (parameter.kind == UpdateParameter::Kind::TTL) {
                return invalid("Global TTL on the BATCH statement is not supported."_as);
            }
        }
        if (!has_timestamp(params)) {
            return {};
        }
        for (const BatchedWrite& write : batched) {
            if (has_timestamp(*write.plan->using_parameters)) {
                return invalid("Timestamp must be set either on BATCH or individual statements"_as);
            }
        }
        if (kind == Batch::Kind::COUNTER) {
            return invalid("Cannot provide custom timestamp for counter BATCH"_as);
        }
        return conditional ? Optional<Failure>{invalid("Cannot provide custom timestamp for conditional BATCH"_as)} : Optional<Failure>{};
    }

    // a COUNTER batch holds only counter updates; a LOGGED batch none; no batch both kinds
    static Optional<Failure> batch_kind_failure(const DynamicArray<BatchedWrite>& batched, Batch::Kind kind) {
        bool any_counter = false;
        bool any_regular = false;
        for (const BatchedWrite& write : batched) {
            bool counter = schema::has_counters(*write.plan->table);
            any_counter  = any_counter || counter;
            any_regular  = any_regular || !counter;
        }
        if (kind == Batch::Kind::COUNTER && any_regular) {
            return invalid("Only counter mutations are allowed in COUNTER batches"_as);
        }
        if (any_counter && any_regular) {
            return invalid("Counter and non-counter mutations cannot exist in the same batch"_as);
        }
        if (kind == Batch::Kind::LOGGED && any_counter) {
            return invalid("Cannot include a counter statement in a logged batch"_as);
        }
        return {};
    }

    // warns through `sink`, or fails, when the batch passes Cassandra's size limits
    static Optional<Failure> batch_size_failure(const DynamicArray<BoundWrite>& writes, RowSink sink) {
        // @note as in Cassandra, a batch of one statement has no limit
        U64 bytes = writes.length > 1 ? batch_bytes(writes) : 0;
        if (bytes > MAX_BATCH_BYTES) {
            return invalid("Batch too large"_as);
        }
        if (bytes > WARN_BATCH_BYTES) {
            sink.warn(sink.context, batch_size_warning(writes, bytes));
        }
        return {};
    }

    Expected<BoundWrites, Failure> bind_batch(
        Batch::Kind kind, const UsingParameters& params, const DynamicArray<BatchedWrite>& batched, const EvalContext& ctx, WriteTime time
    ) {
        ZoneScopedN("engine::bind_batch");
        bool conditional = false;
        for (const BatchedWrite& write : batched) {
            conditional = conditional || is_conditional(*write.plan);
        }
        if (Optional<Failure> failure = batch_parameters_failure(kind, params, batched, conditional)) {
            return Unexpected<Failure>{move(*failure)};
        }
        if (conditional && kind == Batch::Kind::COUNTER) {
            return fail("Cannot provide conditions on counter BATCH"_as);
        }
        if (Optional<Failure> failure = batch_kind_failure(batched, kind)) {
            return Unexpected<Failure>{move(*failure)};
        }
        auto bound_params = bind_parameters(params, ctx);
        if (!bound_params) {
            return fail(move(bound_params.error()));
        }

        BoundWrites out{.writes = {}, .checked = {}, .form = ConditionalForm::Batch};
        for (const BatchedWrite& write : batched) {
            EvalContext write_ctx = ctx;
            write_ctx.values      = write.values;
            if (conditional) {
                auto bound = bind_conditional(*write.plan, write_ctx, time);
                if (!bound) {
                    return Unexpected<Failure>{move(bound.error())};
                }
                push_back(out.writes, bound->write);
                push_back(out.checked, move(*bound));
                continue;
            }
            auto bound = bind_write(*write.plan, write_ctx, time, bound_params->timestamp_us);
            if (!bound) {
                return Unexpected<Failure>{move(bound.error())};
            }
            push_back(out.writes, move(*bound));
        }
        return out;
    }

    // ========================================================================
    // applying
    // ========================================================================
    coroutine::Task<void> preload_writes(pager::ReadHandle tx, const BoundWrites& bound) {
        constexpr U64 MAX_CONCURRENT = 32;

        if (bound.writes.length == 1) {
            co_return co_await preload_write(tx, bound.writes[0]);
        }
        DynamicArray<const BoundWrite*> writes;
        for (const BoundWrite& write : bound.writes) {
            push_back(writes, &write);
        }
        for (U64 i = 0; bound.writes.length == 0 && i < bound.checked.length; i++) {
            push_back(writes, &bound.checked[i].write);
        }
        for (U64 i = 0; i < writes.length; i += MAX_CONCURRENT) {
            TArrayView<const BoundWrite*> some{writes.ptr + i, min(MAX_CONCURRENT, writes.length - i)};
            co_await coroutine::when_all(some, [tx](const BoundWrite* write) { return preload_write(tx, *write); });
        }
    }

    coroutine::Task<ExecutionResult> apply_writes(pager::WriteHandle tx, BoundWrites& bound, S64 now_ms, RowSink sink) {
        ZoneScopedN("engine::apply_writes");
        if (Optional<Failure> failure = batch_size_failure(bound.writes, sink)) {
            co_return move(*failure);
        }
        if (bound.checked.length > 0) {
            for (ConditionalWrite& write : bound.checked) {
                write.write.stamp.now_ms = now_ms;
            }
            co_return co_await execute_conditional(tx, sink, now_ms, bound.form, bound.checked);
        }
        for (BoundWrite& write : bound.writes) {
            write.stamp.now_ms = now_ms;
            if (Optional<Failure> failure = co_await apply_write(tx, write)) {
                co_return move(*failure);
            }
        }
        co_return Done{};
    }
}
