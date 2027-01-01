module;
#include <coroutine>

export module plexdb.aio;

import plexdb.base;
import plexdb.os;
import plexdb.coroutine;
import plexdb.event_loop;
import plexdb.os.uring;
import plexdb.arena;

using namespace plexdb;

export namespace plexdb::aio {
    // @invariant one that fails or is cut short stops the process as it completes (os::check_io)
    using FileReadFunctor  = AutoFunctor<coroutine::Task<>(os::Handle, Rng1U64 rng, void* out)>;
    using FileWriteFunctor = AutoFunctor<coroutine::Task<>(os::Handle, Rng1U64 rng, const void* in)>;
    using FileSyncFunctor  = AutoFunctor<coroutine::Task<>(os::Handle)>;
    using WakeAfterFunctor = AutoFunctor<void(coroutine::WaitQueue*, U64 microseconds)>;

    struct FileIOContext {
        FileReadFunctor  read;
        FileWriteFunctor write;
        FileSyncFunctor  sync;
        // @optional
        // wakes the queue once, after the delay. A later call replaces the one before, and a null
        // queue only forgets it
        WakeAfterFunctor wake_after;
        EventWatcher     watcher; // reports completions; empty when the operations block

        // @note no defaults: a backend that lacks an operation does not compile
        FileIOContext(FileReadFunctor read, FileWriteFunctor write, FileSyncFunctor sync, WakeAfterFunctor wake_after, EventWatcher watcher = {});
    };

    coroutine::Task<> file_read(FileIOContext& ctx, os::Handle file, Rng1U64 rng, void* out);
    coroutine::Task<> file_write(FileIOContext& ctx, os::Handle file, Rng1U64 rng, const void* in);
    coroutine::Task<> file_sync(FileIOContext& ctx, os::Handle file);

    FileIOContext create_aio_async_file_io_context(os::AIOContext* aio_ctx, arena::Arena& arena, EventLoop& loop);
    FileIOContext create_uring_async_file_io_context(uring::Ring* ring, arena::Arena& arena, EventLoop& loop);
    FileIOContext create_sync_file_io_context();
}
