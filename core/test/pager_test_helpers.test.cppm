module;
#include <coroutine>

export module plexdb.test.pager_helpers;

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.pager;
import plexdb.pager.wal;
import plexdb.coroutine;

using namespace plexdb;

export {
    extern aio::FileIOContext g_test_sync_file_io_ctx;
    extern aio::EventConsumer g_test_sync_consumer;
    extern os::Poll           g_test_poll;

    // the synchronous context with its read, write and sync replaced
    aio::FileIOContext test_io_context(aio::FileReadFunctor read, aio::FileWriteFunctor write, aio::FileSyncFunctor sync);

    // @note checkpoints after every commit, so tests observe the db file directly
    // @note small WALs keep the zero-fill on create cheap
    inline constexpr wal::Sizing   TEST_WAL_SIZING{.initial_bytes = 16_kb};
    inline constexpr pager::Config TEST_PAGER_CONFIG{
        .checkpoint_interval = 1,
        .wal_initial_bytes   = TEST_WAL_SIZING.initial_bytes,
    };

    // opens an existing database
    coroutine::Task<> open_test_pager(Pager & p, os::Handle f, os::Handle wal);
    coroutine::Task<> open_test_pager(Pager & p, pager::PagerOptions options);

    // formats an empty file
    coroutine::Task<> create_test_pager(Pager & p, os::Handle f, os::Handle wal, U64 page_size);
    coroutine::Task<> create_test_pager(Pager & p, pager::PagerOptions options);

    coroutine::Task<> close_test_pager(Pager & p);

    // an empty WAL; pass the id of the database that is to open it
    coroutine::Task<Wal> create_test_wal(os::Handle f, U64 page_size, U64 database_id = 0);
    U64                  database_id_of(os::Handle db);

    // Runs a test coroutine to completion from a plain test body.
    template<typename T>
    T run_test_task(coroutine::Task<T> task) {
        return aio::run(g_test_poll, move(task), g_test_sync_consumer);
    }

    // Lets every coroutine woken so far run, and whatever they wake in turn, before the
    // caller continues.
    coroutine::Task<> settle();
}
