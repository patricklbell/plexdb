module;
#include <plexdb/macros/macros.h>
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

export module plexdb.aio;

import plexdb.base;
import plexdb.os;
import plexdb.coroutine;
import plexdb.threads;
import plexdb.os.uring;
import plexdb.arena;

using namespace plexdb;

export namespace plexdb::aio {
    // ========================================================================
    // Event sources
    //   An event consumer turns poll events into wakes. run() calls on_block for every
    //   consumer right before it blocks, so work queued on one consumer by a coroutine woken
    //   through another is submitted before the wait.
    // ========================================================================
    using OnUnblockFunctor = AutoFunctor<void(const TArrayView<os::PollEvent>&)>;
    using OnBlockFunctor   = AutoFunctor<void()>;
    struct EventConsumer {
        // @note 0 for a consumer that never needs to wait, such as synchronous file io
        U64              max_events = 0;
        OnUnblockFunctor on_unblock{};

        // @optional
        OnBlockFunctor on_block{};
    };

    // Sets `fired` when the notifier is signalled.
    // @note non-movable: the consumer points at `fired`
    struct Interrupt {
        coroutine::Event fired;
        EventConsumer    consumer;

        Interrupt(os::Notifier& notifier, os::Poll& poll);
        Interrupt(const Interrupt&)            = delete;
        Interrupt& operator=(const Interrupt&) = delete;
    };

    // check if there is an event for this handle
    bool has_event_for(const TArrayView<os::PollEvent>& events, os::Handle handle);

    // ========================================================================
    // run
    //   Runs `task` as the root coroutine and returns its result, waiting on the poll for the
    //   consumers' events whenever no coroutine is ready. Call it from plain code, never from
    //   inside a coroutine; see coroutine::run.
    // ========================================================================
    template<typename T, typename... Cs>
    T run(os::Poll& poll, coroutine::Task<T> task, Cs&... consumers) {
        U64 max_event_count = (consumers.max_events + ... + U64(0));
        U64 storage_count   = max(max_event_count, U64(1));

        threads::Scope                  scratch        = threads::scratch();
        os::PollEvent*                  events_storage = arena::push_array<os::PollEvent>(*scratch.arena, storage_count);
        CappedTArrayView<os::PollEvent> events_view{events_storage, storage_count, 0};

        auto block = [&]() -> bool {
            if (max_event_count == 0) {
                return false;
            }
            auto on_block = [](auto& c) {
                if (c.on_block) {
                    c.on_block();
                }
            };
            (on_block(consumers), ...);

            events_view.cap = 0;
            {
                ZoneScopedNC("loop::epoll_wait", 0x808080);
                os::block_until_poll_unblocks_wth_events(poll, &events_view);
            }
            FrameMarkNamed("loop");
            TArrayView<os::PollEvent> events{events_view.ptr, events_view.cap};

            auto on_unblock = [&events](auto& c) {
                if (c.on_unblock) {
                    c.on_unblock(events);
                }
            };
            (on_unblock(consumers), ...);
            return true;
        };
        return coroutine::run(plexdb::move(task), block);
    }

    // ========================================================================
    // File I/O
    // ========================================================================
    // operations return the bytes done (0 for sync and resize) or a negated errno. The functions
    // below stop the process on any result but the complete one, so their callers never see a failure
    // @invariant a backend stops the process itself when an operation nobody waits for any more fails
    using FileReadFunctor  = AutoFunctor<coroutine::Task<S64>(os::Handle, Rng1U64 rng, void* out)>;
    using FileWriteFunctor = AutoFunctor<coroutine::Task<S64>(os::Handle, Rng1U64 rng, const void* in)>;
    using FileSyncFunctor  = AutoFunctor<coroutine::Task<S64>(os::Handle)>;
    // @note resize and size are synchronous: they change or read file metadata only
    using FileResizeFunctor = AutoFunctor<S64(os::Handle, U64 byte_count)>;
    using FileSizeFunctor   = AutoFunctor<U64(os::Handle)>;
    using DelayFunctor      = AutoFunctor<coroutine::Task<>(U64 microseconds)>;
    using ClockFunctor      = AutoFunctor<S64()>;

    struct FileIOContext {
        FileReadFunctor   read;
        FileWriteFunctor  write;
        FileSyncFunctor   sync;
        FileResizeFunctor resize; // zero-fills when growing
        FileSizeFunctor   size;
        // @optional
        // @note at most one pending
        DelayFunctor delay;
        // microseconds, same clock as `delay`
        ClockFunctor now_us;

        // @note no defaults: a backend that lacks an operation does not compile
        FileIOContext(
            FileReadFunctor read, FileWriteFunctor write, FileSyncFunctor sync, FileResizeFunctor resize, FileSizeFunctor size, DelayFunctor delay,
            ClockFunctor now_us
        );
    };

    coroutine::Task<> file_read(FileIOContext& ctx, os::Handle file, Rng1U64 rng, void* out);
    coroutine::Task<> file_write(FileIOContext& ctx, os::Handle file, Rng1U64 rng, const void* in);
    coroutine::Task<> file_sync(FileIOContext& ctx, os::Handle file);
    void              file_resize(FileIOContext& ctx, os::Handle file, U64 byte_count);
    U64               file_size(FileIOContext& ctx, os::Handle file);

    Pair<FileIOContext, EventConsumer> create_aio_async_file_io_context(os::AIOContext* aio_ctx, arena::Arena& arena, os::Poll& poll);
    Pair<FileIOContext, EventConsumer> create_uring_async_file_io_context(uring::Ring* ring, arena::Arena& arena, os::Poll& poll);
    FileIOContext                      create_sync_file_io_context();
}
