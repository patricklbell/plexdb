module;
#include <coroutine>

module plexdb.test.pager_helpers;

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.pager;
import plexdb.pager.wal;
import plexdb.coroutine;

using namespace plexdb;

aio::FileIOContext g_test_sync_file_io_ctx = aio::create_sync_file_io_context();
aio::EventConsumer g_test_sync_consumer{};
os::Poll           g_test_poll{};

aio::FileIOContext test_io_context(aio::FileReadFunctor read, aio::FileWriteFunctor write, aio::FileSyncFunctor sync) {
    aio::FileIOContext ctx = aio::create_sync_file_io_context();
    ctx.read               = move(read);
    ctx.write              = move(write);
    ctx.sync               = move(sync);
    return ctx;
}

static pager::PagerFiles one_wal(os::Handle f, os::Handle wal) {
    return pager::PagerFiles{
        .db = f, .wal = {wal, os::zero_handle()}
    };
}

coroutine::Task<> open_test_pager(Pager& p, pager::PagerFiles files, pager::Config config) {
    bool created = co_await pager::open(p, g_test_sync_file_io_ctx, files, config);
    assert_true(!created, "expected an existing database");
}

coroutine::Task<> open_test_pager(Pager& p, os::Handle f, os::Handle wal) {
    co_await open_test_pager(p, one_wal(f, wal), TEST_PAGER_CONFIG);
}

coroutine::Task<> create_test_pager(Pager& p, pager::PagerFiles files, U64 page_size, pager::Config config) {
    config.page_size = page_size;
    bool created     = co_await pager::open(p, g_test_sync_file_io_ctx, files, config);
    assert_true(created, "expected an empty file");
}

coroutine::Task<> create_test_pager(Pager& p, os::Handle f, os::Handle wal, U64 page_size) {
    co_await create_test_pager(p, one_wal(f, wal), page_size, TEST_PAGER_CONFIG);
}

coroutine::Task<> close_test_pager(Pager& p) {
    co_await pager::close(p);
}

coroutine::Task<Wal> create_test_wal(os::Handle f, U64 page_size) {
    Wal w{.file = f, .sizing = TEST_WAL_SIZING};
    co_await wal::create(w, g_test_sync_file_io_ctx, page_size);
    co_return move(w);
}

coroutine::Task<> settle() {
    while (coroutine::has_ready()) {
        co_await coroutine::yield();
    }
}
