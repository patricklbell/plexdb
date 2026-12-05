module;
#include <coroutine>

export module plexdb.test.pager_helpers;

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.pager;
import plexdb.pager.wal;
import plexdb.pager.types;
import plexdb.coroutine;

using namespace plexdb;

export {
    inline auto               g_test_sync_file_io_ctx = aio::create_sync_file_io_context();
    inline aio::EventConsumer g_test_sync_consumer{};

    // the synchronous context with its read, write and sync replaced
    inline aio::FileIOContext test_io_context(aio::FileReadFunctor read, aio::FileWriteFunctor write, aio::FileSyncFunctor sync) {
        aio::FileIOContext ctx = aio::create_sync_file_io_context();
        ctx.read               = move(read);
        ctx.write              = move(write);
        ctx.sync               = move(sync);
        return ctx;
    }
    inline os::Poll g_test_poll{};

    // @note checkpoints after every commit, so tests observe the db file directly
    // @note small WALs keep the zero-fill on create cheap
    inline constexpr wal::Sizing   TEST_WAL_SIZING{.initial_bytes = 16_kb};
    inline constexpr pager::Config TEST_PAGER_CONFIG{
        .checkpoint_interval = 1,
        .wal_initial_bytes   = TEST_WAL_SIZING.initial_bytes,
    };

    // opens an existing database
    inline coroutine::Task<> open_test_pager(Pager & p, os::Handle f, os::Handle wal) {
        bool created = co_await pager::open(p, g_test_sync_file_io_ctx, pager::PagerFiles{
                                                                            .db = f, .wal = {wal, os::zero_handle()}
        },
                                            TEST_PAGER_CONFIG);
        assert_true(!created, "expected an existing database");
    }
    inline coroutine::Task<> open_test_pager(Pager & p, pager::PagerFiles files, pager::Config config) {
        bool created = co_await pager::open(p, g_test_sync_file_io_ctx, files, config);
        assert_true(!created, "expected an existing database");
    }

    // formats an empty file
    inline coroutine::Task<> create_test_pager(Pager & p, os::Handle f, os::Handle wal, U64 page_size) {
        pager::Config config = TEST_PAGER_CONFIG;
        config.page_size     = page_size;
        bool created         = co_await pager::open(p, g_test_sync_file_io_ctx, pager::PagerFiles{
                                                                                    .db = f, .wal = {wal, os::zero_handle()}
        },
                                                    config);
        assert_true(created, "expected an empty file");
    }
    inline coroutine::Task<> create_test_pager(Pager & p, pager::PagerFiles files, U64 page_size, pager::Config config) {
        config.page_size = page_size;
        bool created     = co_await pager::open(p, g_test_sync_file_io_ctx, files, config);
        assert_true(created, "expected an empty file");
    }

    inline coroutine::Task<> close_test_pager(Pager & p) {
        co_await pager::close(p);
    }

    inline coroutine::Task<Wal> create_test_wal(os::Handle f, U64 page_size) {
        Wal w{f, TEST_WAL_SIZING};
        co_await wal::create(w, g_test_sync_file_io_ctx, page_size);
        co_return move(w);
    }

    // Runs a test coroutine to completion from a plain test body.
    template<typename T>
    T run_test_task(coroutine::Task<T> task) {
        return aio::run(g_test_poll, move(task), g_test_sync_consumer);
    }

    // Lets every coroutine woken so far run, and whatever they wake in turn, before the
    // caller continues.
    inline coroutine::Task<> settle() {
        while (coroutine::has_ready()) {
            co_await coroutine::yield();
        }
    }
}
