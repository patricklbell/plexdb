module;
#include <plexdb/macros/macros.h>
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

module plexdb.aio;

import plexdb.base;
import plexdb.os;
import plexdb.coroutine;
import plexdb.arena;
import plexdb.threads;
import plexdb.os.uring;
import plexdb.tagged_union;
import plexdb.dynamic.containers;

namespace plexdb::aio {
    static FileResizeFunctor os_file_resize() {
        return FileResizeFunctor{[](os::Handle file, U64 byte_count) {
            return os::file_try_resize_zero(file, byte_count);
        }};
    }

    static FileSizeFunctor os_file_size() {
        return FileSizeFunctor{[](os::Handle file) {
            return os::file_get_stats(file).byte_count;
        }};
    }

    FileIOContext::FileIOContext(
        FileReadFunctor read, FileWriteFunctor write, FileSyncFunctor sync, FileResizeFunctor resize, FileSizeFunctor size, DelayFunctor delay, ClockFunctor now_us
    )
        : read(plexdb::move(read))
        , write(plexdb::move(write))
        , sync(plexdb::move(sync))
        , resize(plexdb::move(resize))
        , size(plexdb::move(size))
        , delay(plexdb::move(delay))
        , now_us(plexdb::move(now_us)) {
    }

    coroutine::Task<> file_read(FileIOContext& ctx, os::Handle file, Rng1U64 rng, void* dst) {
        assert_true(ctx.read && ctx.sync, "Invalid io ctx for read");
        ZoneScopedNC("io::file_read", 0x40A0C0);
        ZoneValue(rng.end - rng.start);
        os::check_io("file read", co_await ctx.read(file, rng, dst), S64(rng.end - rng.start));
    }

    coroutine::Task<> file_write(FileIOContext& ctx, os::Handle file, Rng1U64 rng, const void* src) {
        assert_true(ctx.write && ctx.sync, "Invalid io ctx for write");
        ZoneScopedNC("io::file_write", 0x4080C0);
        ZoneValue(rng.end - rng.start);
        os::check_io("file write", co_await ctx.write(file, rng, src), S64(rng.end - rng.start));
    }

    coroutine::Task<> file_sync(FileIOContext& ctx, os::Handle file) {
        assert_true(!!ctx.sync, "Invalid io ctx for sync");
        ZoneScopedNC("io::file_sync", 0x4040C0);
        os::check_io("file sync", co_await ctx.sync(file), 0);
    }

    void file_resize(FileIOContext& ctx, os::Handle file, U64 byte_count) {
        os::check_io("file resize", ctx.resize(file, byte_count), 0);
    }

    U64 file_size(FileIOContext& ctx, os::Handle file) {
        return ctx.size(file);
    }

    // an operation in flight, and where its coroutine expects the result
    struct Waiter {
        coroutine::Waker waker{};
        S64*             result = nullptr;
    };

    static auto wait_for(Waiter* waiter, S64* result) {
        return coroutine::Awaitable{
            [waiter, result](coroutine::Waker w) { *waiter = Waiter{.waker = w, .result = result}; },
            []() {},
            [waiter]() {
                *waiter = {};
            }
        };
    }

    static void deliver(Waiter& waiter, const char* operation, S64 result, S64 expected) {
        if (waiter.result == nullptr) {
            os::check_io(operation, result, expected);
            return;
        }
        *waiter.result = result;
        coroutine::wake(waiter.waker);
        waiter = {};
    }

    Pair<FileIOContext, EventConsumer> create_aio_async_file_io_context(os::AIOContext* aio_ctx, arena::Arena& arena, os::Poll& poll) {
        assert_true(aio_ctx && static_cast<bool>(*aio_ctx), "invalid os aio ctx, cannot create async io file io interface");

        struct PendingOp {
            Waiter      waiter;
            const char* operation;
            S64         byte_count;
        };

        struct State {
            os::AIOContext*      aio_ctx;
            PendingOp*           ops; // arena[max_ops]
            coroutine::WaitQueue slot_waiters{};
        };

        U64   max_events = aio_ctx->max_ops;
        auto* ops        = default_construct_placement_array(arena::push_array_no_zero<PendingOp>(arena, max_events), max_events);
        auto* completed  = arena::push_array_no_zero<os::AIOCompletion>(arena, max_events);
        auto* state      = new (arena::push_array_no_zero<State>(arena, 1)) State{aio_ctx, ops};

        os::poll_unblock_on(poll, aio_ctx->notifier);

        auto perform = [state](const char* operation, U64 byte_count, auto submit) -> coroutine::Task<S64> {
            S64 slot;
            while ((slot = submit()) == os::AIO_SLOTS_BUSY) {
                co_await coroutine::wait(state->slot_waiters);
            }
            if (slot < 0) {
                co_return slot;
            }
            PendingOp& op = state->ops[slot];
            op            = PendingOp{.waiter = {}, .operation = operation, .byte_count = S64(byte_count)};
            S64 result    = 0;
            co_await wait_for(&op.waiter, &result);
            co_return result;
        };

        auto read_fn = FileReadFunctor{[state, perform](os::Handle f, Rng1U64 rng, void* out) {
            return perform("file read", rng.end - rng.start, [=]() { return os::aio_submit_read(*state->aio_ctx, f, rng, out); });
        }};

        auto write_fn = FileWriteFunctor{[state, perform](os::Handle f, Rng1U64 rng, const void* in) {
            return perform("file write", rng.end - rng.start, [=]() { return os::aio_submit_write(*state->aio_ctx, f, rng, in); });
        }};

        auto sync_fn = FileSyncFunctor{[state, perform](os::Handle f) {
            return perform("file sync", 0, [=]() { return os::aio_submit_sync(*state->aio_ctx, f); });
        }};

        EventConsumer consumer{
            .max_events = max_events,
            .on_unblock = OnUnblockFunctor{[state, completed](const TArrayView<os::PollEvent>& events) {
                if (!has_event_for(events, state->aio_ctx->notifier)) {
                    return;
                }
                os::aio_notifier_drain(state->aio_ctx->notifier);

                U32 n = os::aio_collect_completions(*state->aio_ctx, completed, state->aio_ctx->max_ops);
                for (U32 i = 0; i < n; i++) {
                    PendingOp& op = state->ops[completed[i].slot];
                    deliver(op.waiter, op.operation, completed[i].result, op.byte_count);
                    coroutine::wake_one(state->slot_waiters);
                }
            }}
        };

        return {
            FileIOContext{plexdb::move(read_fn), plexdb::move(write_fn), plexdb::move(sync_fn), os_file_resize(), os_file_size(), DelayFunctor{}, ClockFunctor{&os::monotonic_us}},
            plexdb::move(consumer)
        };
    }

    struct Chunk {
        Rng1U64 rng;
        U64     offset; // of rng.start within the whole range
        S64     result = 0;
    };

    // runs `one` on pieces of `rng` of at most `buf_size` bytes, concurrently. Returns the bytes done,
    // or the first error
    template<typename OneFn>
    static coroutine::Task<S64> in_chunks(U64 buf_size, Rng1U64 rng, OneFn one) {
        U64 total = rng.end - rng.start;
        if (total <= buf_size) {
            co_return co_await one(Chunk{.rng = rng, .offset = 0});
        }
        // @note heap: other operations use scratch while this suspends
        U64                 count = (total + buf_size - 1) / buf_size;
        DynamicArray<Chunk> chunks;
        resize(chunks, count);
        for (U64 i = 0; i < count; i++) {
            U64 start = rng.start + i * buf_size;
            chunks[i] = Chunk{
                .rng    = Rng1U64{.start = start, .end = min(start + buf_size, rng.end)},
                .offset = start - rng.start
            };
        }
        co_await coroutine::when_all(TArrayView<Chunk>{chunks.ptr, chunks.length}, [&one](Chunk& c) -> coroutine::Task<> {
            c.result = co_await one(c);
        });
        S64 done = 0;
        for (const Chunk& c : chunks) {
            if (c.result < 0) {
                co_return c.result;
            }
            done += c.result;
        }
        co_return done;
    }

    Pair<FileIOContext, EventConsumer> create_uring_async_file_io_context(uring::Ring* ring, arena::Arena& arena, os::Poll& poll) {
        assert_true(ring && static_cast<bool>(*ring) && !os::is_zero_handle(ring->event_fd), "invalid ring for async file io context");

        static constexpr U32 MAX_SYNC_SLOTS = 64;

        // @note the completion copies a read out and releases the buffer itself: the woken
        // coroutine runs later, and may be destroyed before it does
        struct PendingOp {
            Waiter waiter;
            void*  dst;
            U32    byte_count;
        };

        struct State {
            uring::Ring*         ring;
            U64                  buf_size;
            U32                  buf_count;
            PendingOp*           ops;        // arena[buf_count]
            bool*                buf_in_use; // arena[buf_count]
            U32                  next_free_buf = 0;
            coroutine::WaitQueue buf_waiters{};
            Waiter               syncs[MAX_SYNC_SLOTS]{};
            bool                 sync_in_use[MAX_SYNC_SLOTS]{};
            coroutine::WaitQueue sync_waiters{};
            uring::DelayDuration delay{};
            coroutine::Waker     delay_waker{};
            U64                  delay_token = 0; // latest delay

            U32 try_acquire_buf() {
                U32 cur = next_free_buf;
                for (U32 i = 0; i < buf_count; ++i) {
                    if (!buf_in_use[cur]) {
                        buf_in_use[cur] = true;
                        next_free_buf   = (cur + 1) % buf_count;
                        return cur;
                    }
                    cur = (cur + 1) % buf_count;
                }
                return MAX_U32;
            }

            coroutine::Task<U32> acquire_buf() {
                U32 idx;
                while ((idx = try_acquire_buf()) == MAX_U32) {
                    ZoneScopedNC("uring::file_buf_wait", 0xC04040);
                    co_await coroutine::wait(buf_waiters);
                }
                co_return idx;
            }

            void release_buf(U32 idx) {
                buf_in_use[idx] = false;
                coroutine::wake_one(buf_waiters);
            }

            coroutine::Task<U32> acquire_sync_slot() {
                for (;;) {
                    for (U32 i = 0; i < MAX_SYNC_SLOTS; i++) {
                        if (!sync_in_use[i]) {
                            sync_in_use[i] = true;
                            co_return i;
                        }
                    }
                    co_await coroutine::wait(sync_waiters);
                }
            }

            void release_sync_slot(U32 idx) {
                sync_in_use[idx] = false;
                coroutine::wake_one(sync_waiters);
            }
        };

        os::poll_unblock_on(poll, ring->event_fd);

        U32 buf_count = ring->buffer_count;
        U64 buf_size  = ring->buffer_size;

        auto* ops    = arena::push_array<PendingOp>(arena, buf_count);
        auto* in_use = arena::push_array<bool>(arena, buf_count);
        auto* state  = new (arena::push_array_no_zero<State>(arena, 1)) State{ring, buf_size, buf_count, ops, in_use};

        auto read_one_buffer = [state](os::Handle file, Rng1U64 rng, void* dst) -> coroutine::Task<S64> {
            U32 buf_idx                    = co_await state->acquire_buf();
            state->ops[buf_idx].dst        = dst;
            state->ops[buf_idx].byte_count = U32(rng.end - rng.start);

            ZoneScopedN("uring::file_read");
            bool pushed = uring::sqe_push_file_read(*state->ring, file, buf_idx, rng.start, U32(rng.end - rng.start), U64(buf_idx));
            assert_true_always(pushed, "failed to submit io_uring file read SQE");
            S64 result = 0;
            co_await wait_for(&state->ops[buf_idx].waiter, &result);
            co_return result;
        };

        auto read_fn = FileReadFunctor{[state, read_one_buffer](os::Handle file, Rng1U64 rng, void* dst) -> coroutine::Task<S64> {
            co_return co_await in_chunks(state->buf_size, rng, [file, dst, &read_one_buffer](const Chunk& c) -> coroutine::Task<S64> {
                co_return co_await read_one_buffer(file, c.rng, static_cast<U8*>(dst) + c.offset);
            });
        }};

        auto write_one_buffer = [state](os::Handle file, Rng1U64 rng, const void* src) -> coroutine::Task<S64> {
            U32 buf_idx = co_await state->acquire_buf();

            U32 count = U32(rng.end - rng.start);
            os::memory_copy(state->ring->buffers + U64(buf_idx) * state->buf_size, src, count);
            state->ops[buf_idx].dst        = nullptr;
            state->ops[buf_idx].byte_count = count;

            ZoneScopedN("uring::file_write");
            bool pushed = uring::sqe_push_file_write(*state->ring, file, buf_idx, rng.start, count, U64(buf_idx));
            assert_true_always(pushed, "failed to submit io_uring file write SQE");
            S64 result = 0;
            co_await wait_for(&state->ops[buf_idx].waiter, &result);
            co_return result;
        };

        auto write_fn = FileWriteFunctor{[state, write_one_buffer](os::Handle file, Rng1U64 rng, const void* src) -> coroutine::Task<S64> {
            co_return co_await in_chunks(state->buf_size, rng, [file, src, &write_one_buffer](const Chunk& c) -> coroutine::Task<S64> {
                co_return co_await write_one_buffer(file, c.rng, static_cast<const U8*>(src) + c.offset);
            });
        }};

        auto sync_fn = FileSyncFunctor{[state](os::Handle file) -> coroutine::Task<S64> {
            ZoneScopedNC("uring::fsync", 0x4040C0);
            U32  sync_idx = co_await state->acquire_sync_slot();
            bool pushed   = uring::sqe_push_file_sync(*state->ring, file, U64(sync_idx));
            assert_true_always(pushed, "failed to submit io_uring file sync SQE");
            S64 result = 0;
            co_await wait_for(&state->syncs[sync_idx], &result);
            co_return result;
        }};

        auto delay_fn = DelayFunctor{[state](U64 microseconds) -> coroutine::Task<> {
            state->delay = uring::delay_duration(microseconds);
            bool pushed  = uring::sqe_push_delay(*state->ring, &state->delay, ++state->delay_token);
            assert_true_always(pushed, "failed to submit io_uring delay SQE");
            co_await coroutine::Awaitable{
                [s = state](coroutine::Waker w) { s->delay_waker = w; },
                []() {},
                [s = state]() {
                    s->delay_waker = {};
                }
            };
        }};

        EventConsumer consumer{
            .max_events = U64(buf_count) + MAX_SYNC_SLOTS,
            .on_unblock = OnUnblockFunctor{[state](const TArrayView<os::PollEvent>& events) {
                if (!has_event_for(events, state->ring->event_fd)) {
                    return;
                }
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
                            auto& op = state->ops[ev.buffer_idx];
                            // @note without a waiter `dst` may be gone
                            if (op.waiter.result && op.dst && ev.result > 0) {
                                os::memory_copy(op.dst, state->ring->buffers + U64(ev.buffer_idx) * state->buf_size, U64(ev.result));
                            }
                            deliver(op.waiter, "file read", ev.result, op.byte_count);
                            state->release_buf(ev.buffer_idx);
                        } else if constexpr (SameAs<T, uring::FileWriteEvent>) {
                            auto& op = state->ops[ev.buffer_idx];
                            deliver(op.waiter, "file write", ev.result, op.byte_count);
                            state->release_buf(ev.buffer_idx);
                        } else if constexpr (SameAs<T, uring::FileSyncEvent>) {
                            deliver(state->syncs[ev.token], "file sync", ev.result, 0);
                            state->release_sync_slot(U32(ev.token));
                        } else if constexpr (SameAs<T, uring::DelayEvent>) {
                            // @note a cancelled delay still completes
                            if (ev.token == state->delay_token) {
                                coroutine::wake(state->delay_waker);
                            }
                        }
                    });
                }
            }},
            .on_block   = OnBlockFunctor{[state]() {
                ZoneScopedN("loop::file_submit");
                uring::sqe_submit_non_blocking(*state->ring);
            }}
        };

        return {
            FileIOContext{plexdb::move(read_fn), plexdb::move(write_fn), plexdb::move(sync_fn), os_file_resize(), os_file_size(), plexdb::move(delay_fn), ClockFunctor{&os::monotonic_us}},
            plexdb::move(consumer)
        };
    }

    FileIOContext create_sync_file_io_context() {
        return FileIOContext{
            FileReadFunctor{[](os::Handle f, Rng1U64 rng, void* dst) -> coroutine::Task<S64> {
                co_return os::file_try_read(f, rng, dst);
            }},
            FileWriteFunctor{[](os::Handle f, Rng1U64 rng, const void* src) -> coroutine::Task<S64> {
                co_return os::file_try_write(f, rng, src);
            }},
            FileSyncFunctor{[](os::Handle f) -> coroutine::Task<S64> {
                co_return os::file_try_sync(f);
            }},
            os_file_resize(),
            os_file_size(),
            DelayFunctor{},
            ClockFunctor{&os::monotonic_us},
        };
    }

    bool has_event_for(const TArrayView<os::PollEvent>& events, os::Handle handle) {
        for (const auto& ev : events) {
            if (ev.handle == handle) {
                return true;
            }
        }
        return false;
    }

    Interrupt::Interrupt(os::Notifier& notifier, os::Poll& poll) {
        os::poll_unblock_on(poll, notifier);
        consumer = EventConsumer{
            .max_events = 1,
            .on_unblock = OnUnblockFunctor{[this, &notifier](const TArrayView<os::PollEvent>& events) {
                if (!has_event_for(events, notifier.read)) {
                    return;
                }
                os::drain_notifier(notifier);
                coroutine::set(fired);
            }}
        };
    }
}
