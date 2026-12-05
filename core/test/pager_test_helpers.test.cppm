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
    inline os::Poll           g_test_poll{};

    // @note checkpoints after every commit, so tests observe the db file directly
    // @note small WALs keep the zero-fill on create cheap
    inline constexpr wal::Sizing   TEST_WAL_SIZING{.initial_bytes = 16_kb};
    inline constexpr pager::Config TEST_PAGER_CONFIG{
        .checkpoint_interval = 1,
        .wal_initial_bytes   = TEST_WAL_SIZING.initial_bytes,
    };

    inline coroutine::Task<Pager> test_pager(os::Handle f) {
        Pager p;
        co_await pager::init(p, &g_test_sync_file_io_ctx, f, TEST_PAGER_CONFIG);
        co_return move(p);
    }
    inline coroutine::Task<Pager> test_pager(os::Handle f, os::Handle wal) {
        Pager p;
        co_await pager::init(p, &g_test_sync_file_io_ctx, f, wal, TEST_PAGER_CONFIG);
        co_return move(p);
    }

    inline coroutine::Task<Pager> test_pager(os::Handle f, pager::WalFiles wal, pager::Config config) {
        Pager p;
        co_await pager::init(p, &g_test_sync_file_io_ctx, f, wal, config);
        co_return move(p);
    }

    inline coroutine::Task<Pager> create_test_pager(os::Handle f, U64 page_size) {
        pager::Header header = co_await pager::create(g_test_sync_file_io_ctx, f, page_size);
        co_return Pager{&g_test_sync_file_io_ctx, f, header, TEST_PAGER_CONFIG};
    }
    inline coroutine::Task<Pager> create_test_pager(os::Handle f, os::Handle wal, U64 page_size) {
        Pager         p;
        pager::Header header = co_await pager::create(g_test_sync_file_io_ctx, f, page_size);
        co_await pager::init(p, &g_test_sync_file_io_ctx, f, wal, header, TEST_PAGER_CONFIG);
        co_return move(p);
    }

    inline coroutine::Task<Pager> create_test_pager(os::Handle f, pager::WalFiles wal, U64 page_size, pager::Config config) {
        Pager         p;
        pager::Header header = co_await pager::create(g_test_sync_file_io_ctx, f, page_size);
        co_await pager::init(p, &g_test_sync_file_io_ctx, f, wal, header, config);
        co_return move(p);
    }

    inline coroutine::Task<> destroy_test_pager(Pager & p) {
        co_await pager::destroy(p);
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
