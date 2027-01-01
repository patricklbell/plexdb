module;
#include <plexdb/macros/macros.h>
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

module plexdb.aio;

import plexdb.base;
import plexdb.os;
import plexdb.coroutine;
import plexdb.event_loop;
import plexdb.arena;
import plexdb.threads;
import plexdb.os.uring;
import plexdb.tagged_union;
import plexdb.dynamic.containers;

namespace plexdb::aio {
    FileIOContext::FileIOContext(FileReadFunctor read, FileWriteFunctor write, FileSyncFunctor sync, WakeAfterFunctor wake_after, EventWatcher watcher)
        : read(plexdb::move(read))
        , write(plexdb::move(write))
        , sync(plexdb::move(sync))
        , wake_after(plexdb::move(wake_after))
        , watcher(plexdb::move(watcher)) {
    }

    coroutine::Task<> file_read(FileIOContext& ctx, os::Handle file, Rng1U64 rng, void* dst) {
        assert_true(ctx.read && ctx.sync, "Invalid io ctx for read");
        ZoneScopedNC("io::file_read", 0x40A0C0);
        ZoneValue(rng.end - rng.start);
        co_await ctx.read(file, rng, dst);
    }

    coroutine::Task<> file_write(FileIOContext& ctx, os::Handle file, Rng1U64 rng, const void* src) {
        assert_true(ctx.write && ctx.sync, "Invalid io ctx for write");
        ZoneScopedNC("io::file_write", 0x4080C0);
        ZoneValue(rng.end - rng.start);
        co_await ctx.write(file, rng, src);
    }

    coroutine::Task<> file_sync(FileIOContext& ctx, os::Handle file) {
        assert_true(!!ctx.sync, "Invalid io ctx for sync");
        ZoneScopedNC("io::file_sync", 0x4040C0);
        co_await ctx.sync(file);
    }

    FileIOContext create_aio_async_file_io_context(os::AIOContext* aio_ctx, arena::Arena& arena, EventLoop& loop) {
        assert_true(aio_ctx && static_cast<bool>(*aio_ctx), "invalid os aio ctx, cannot create async io file io interface");

        struct State {
            os::AIOContext*       aio_ctx;
            coroutine::WaitQueue* completed; // arena[max_ops]
            coroutine::WaitQueue  slot_waiters{};
        };

        U64   max_events = aio_ctx->max_ops;
        auto* completed  = default_construct_placement_array(arena::push_array_no_zero<coroutine::WaitQueue>(arena, max_events), max_events);
        auto* slots      = arena::push_array_no_zero<U64>(arena, max_events);
        auto* state      = new (arena::push_array_no_zero<State>(arena, 1)) State{aio_ctx, completed};

        auto read_fn = FileReadFunctor{[state](os::Handle f, Rng1U64 rng, void* out) -> coroutine::Task<> {
            U64 slot;
            while ((slot = os::aio_submit_read(*state->aio_ctx, f, rng, out)) == os::INVALID_AIO_SLOT) {
                co_await coroutine::wait(state->slot_waiters);
            }
            co_await coroutine::wait(state->completed[slot]);
        }};

        auto write_fn = FileWriteFunctor{[state](os::Handle f, Rng1U64 rng, const void* in) -> coroutine::Task<> {
            U64 slot;
            while ((slot = os::aio_submit_write(*state->aio_ctx, f, rng, in)) == os::INVALID_AIO_SLOT) {
                co_await coroutine::wait(state->slot_waiters);
            }
            co_await coroutine::wait(state->completed[slot]);
        }};

        auto sync_fn = FileSyncFunctor{[state](os::Handle f) -> coroutine::Task<> {
            U64 slot;
            while ((slot = os::aio_submit_sync(*state->aio_ctx, f)) == os::INVALID_AIO_SLOT) {
                co_await coroutine::wait(state->slot_waiters);
            }
            co_await coroutine::wait(state->completed[slot]);
        }};

        EventWatcher watcher{
            loop, event_loop::OnEventFunctor{[state, slots](const os::PollEvent&) {
                os::aio_notifier_drain(state->aio_ctx->notifier);

                U32 n = os::aio_collect_completions(*state->aio_ctx, slots, state->aio_ctx->max_ops);
                for (U32 i = 0; i < n; i++) {
                    coroutine::wake_all(state->completed[slots[i]]);
                    coroutine::wake_one(state->slot_waiters);
                }
            }}
        };

        event_loop::watch(watcher, aio_ctx->notifier);
        return FileIOContext{plexdb::move(read_fn), plexdb::move(write_fn), plexdb::move(sync_fn), WakeAfterFunctor{}, plexdb::move(watcher)};
    }

    struct Chunk {
        Rng1U64 rng;
        U64     offset; // of rng.start within the whole range
    };

    // runs `one` on pieces of `rng` of at most `chunk_size` bytes, concurrently
    template<typename OneFn>
    static coroutine::Task<> in_chunks(U64 chunk_size, Rng1U64 rng, OneFn one) {
        U64 total = rng.end - rng.start;
        U64 count = ceil_div(total, chunk_size);
        // @note heap, not scratch: others use the scratch arena while this suspends
        DynamicArray<Chunk> chunks;
        resize(chunks, count);
        for (U64 i = 0; i < count; i++) {
            U64 start = rng.start + i * chunk_size;
            chunks[i] = Chunk{
                .rng    = Rng1U64{.start = start, .end = min(start + chunk_size, rng.end)},
                .offset = start - rng.start
            };
        }
        co_await coroutine::when_all(TArrayView<Chunk>{chunks.ptr, chunks.length}, one);
    }

    FileIOContext create_uring_async_file_io_context(uring::Ring* ring, arena::Arena& arena, EventLoop& loop) {
        assert_true(ring && static_cast<bool>(*ring) && !os::is_zero_handle(ring->event_fd), "invalid ring for async file io context");

        static constexpr U64 MAX_OP_BYTE_COUNT = 1_mb; // larger transfers are split

        struct PendingOp {
            coroutine::WaitQueue completed;
            U32                  byte_count = 0;
            bool                 in_use     = false;
        };

        // @note the kernel uses the caller's memory, which stays valid: a coroutine that waits for
        // an operation always runs to its end
        struct State {
            uring::Ring*          ring;
            PendingOp*            ops;      // arena[op_count]
            U32                   op_count; // at most the completion queue holds
            U32                   next_op = 0;
            coroutine::WaitQueue  op_waiters{};
            uring::DelayDuration  delay{};
            coroutine::WaitQueue* delayed     = nullptr;
            U64                   delay_token = 0; // latest delay

            U32 try_acquire_op(U32 byte_count) {
                for (U32 i = 0; i < op_count; i++) {
                    U32 idx = (next_op + i) % op_count;
                    if (!ops[idx].in_use) {
                        ops[idx].in_use     = true;
                        ops[idx].byte_count = byte_count;
                        next_op             = (idx + 1) % op_count;
                        return idx;
                    }
                }
                return MAX_U32;
            }

            coroutine::Task<U32> acquire_op(U32 byte_count) {
                U32 idx = try_acquire_op(byte_count);
                return idx != MAX_U32 ? coroutine::finished_task(idx) : wait_for_op(byte_count);
            }

            coroutine::Task<U32> wait_for_op(U32 byte_count) {
                U32 idx;
                while ((idx = try_acquire_op(byte_count)) == MAX_U32) {
                    ZoneScopedNC("uring::file_op_wait", 0xC04040);
                    co_await coroutine::wait(op_waiters);
                }
                co_return idx;
            }

            void complete(const char* name, U64 idx, os::FileResult result) {
                os::check_io(name, result, ops[idx].byte_count);
                ops[idx].in_use = false;
                coroutine::wake_all(ops[idx].completed);
                coroutine::wake_one(op_waiters);
            }
        };

        U32   op_count = ring->queue_depth;
        auto* ops      = default_construct_placement_array(arena::push_array_no_zero<PendingOp>(arena, op_count), op_count);
        auto* state    = new (arena::push_array_no_zero<State>(arena, 1)) State{ring, ops, op_count};

        auto read_one = [state](os::Handle file, Rng1U64 rng, void* dst) -> coroutine::Task<> {
            ZoneScopedN("uring::file_read");
            U32  count  = U32(rng.end - rng.start);
            U32  op     = co_await state->acquire_op(count);
            bool pushed = uring::sqe_push_file_read(*state->ring, file, dst, rng.start, count, op);
            assert_true_always(pushed, "failed to submit io_uring file read SQE");
            co_await coroutine::wait(state->ops[op].completed);
        };

        auto read_fn = FileReadFunctor{[read_one](os::Handle file, Rng1U64 rng, void* dst) -> coroutine::Task<> {
            if (rng.end - rng.start <= MAX_OP_BYTE_COUNT) {
                return read_one(file, rng, dst);
            }
            return in_chunks(MAX_OP_BYTE_COUNT, rng, [file, dst, &read_one](const Chunk& c) -> coroutine::Task<> {
                co_await read_one(file, c.rng, static_cast<U8*>(dst) + c.offset);
            });
        }};

        auto write_one = [state](os::Handle file, Rng1U64 rng, const void* src) -> coroutine::Task<> {
            ZoneScopedN("uring::file_write");
            U32  count  = U32(rng.end - rng.start);
            U32  op     = co_await state->acquire_op(count);
            bool pushed = uring::sqe_push_file_write(*state->ring, file, src, rng.start, count, op);
            assert_true_always(pushed, "failed to submit io_uring file write SQE");
            co_await coroutine::wait(state->ops[op].completed);
        };

        auto write_fn = FileWriteFunctor{[write_one](os::Handle file, Rng1U64 rng, const void* src) -> coroutine::Task<> {
            if (rng.end - rng.start <= MAX_OP_BYTE_COUNT) {
                return write_one(file, rng, src);
            }
            return in_chunks(MAX_OP_BYTE_COUNT, rng, [file, src, &write_one](const Chunk& c) -> coroutine::Task<> {
                co_await write_one(file, c.rng, static_cast<const U8*>(src) + c.offset);
            });
        }};

        auto sync_fn = FileSyncFunctor{[state](os::Handle file) -> coroutine::Task<> {
            ZoneScopedNC("uring::fsync", 0x4040C0);
            U32  op     = co_await state->acquire_op(0);
            bool pushed = uring::sqe_push_file_sync(*state->ring, file, op);
            assert_true_always(pushed, "failed to submit io_uring file sync SQE");
            co_await coroutine::wait(state->ops[op].completed);
        }};

        auto wake_after_fn = WakeAfterFunctor{[state](coroutine::WaitQueue* queue, U64 microseconds) {
            state->delayed = queue;
            if (queue) {
                state->delay = uring::delay_duration(microseconds);
                bool pushed  = uring::sqe_push_delay(*state->ring, &state->delay, ++state->delay_token);
                assert_true_always(pushed, "failed to submit io_uring delay SQE");
            }
        }};

        EventWatcher watcher{
            loop, event_loop::OnEventFunctor{[state](const os::PollEvent&) {
                ZoneScopedN("loop::file_cqes");
                bool has_new_events = uring::ring_drain_event_fd(*state->ring);
                if (!has_new_events) {
                    return;
                }

                while (uring::cqe_get_size(*state->ring) > 0) {
                    auto cqe = uring::cqe_top(*state->ring);
                    uring::cqe_pop(*state->ring, 1);

                    visit(cqe, [state](const auto& ev) {
                        using T = RemoveCVRef<decltype(ev)>;
                        if constexpr (SameAs<T, uring::FileReadEvent>) {
                            state->complete("file read", ev.token, ev.result);
                        } else if constexpr (SameAs<T, uring::FileWriteEvent>) {
                            state->complete("file write", ev.token, ev.result);
                        } else if constexpr (SameAs<T, uring::FileSyncEvent>) {
                            state->complete("file sync", ev.token, ev.result);
                        } else if constexpr (SameAs<T, uring::DelayEvent>) {
                            // @note a replaced delay still completes
                            if (ev.token == state->delay_token && state->delayed) {
                                coroutine::wake_all(*state->delayed);
                                state->delayed = nullptr;
                            }
                        }
                    });
                }
            }},
            event_loop::BeforeWaitFunctor{[state]() {
                ZoneScopedN("loop::file_submit");
                uring::sqe_submit_non_blocking(*state->ring);
            }}
        };

        event_loop::watch(watcher, ring->event_fd);
        return FileIOContext{plexdb::move(read_fn), plexdb::move(write_fn), plexdb::move(sync_fn), plexdb::move(wake_after_fn), plexdb::move(watcher)};
    }

    FileIOContext create_sync_file_io_context() {
        return FileIOContext{
            FileReadFunctor{[](os::Handle f, Rng1U64 rng, void* dst) -> coroutine::Task<> {
                os::file_read(f, rng, dst);
                co_return;
            }},
            FileWriteFunctor{[](os::Handle f, Rng1U64 rng, const void* src) -> coroutine::Task<> {
                os::file_write(f, rng, src);
                co_return;
            }},
            FileSyncFunctor{[](os::Handle f) -> coroutine::Task<> {
                os::file_sync(f);
                co_return;
            }},
            WakeAfterFunctor{},
        };
    }
}
