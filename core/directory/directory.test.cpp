#include <catch2/catch_test_macros.hpp>

#include <plexdb/test_macros/test_macros.h>

import plexdb.base;
import plexdb.os;
import plexdb.pager;
import plexdb.directory;
import plexdb.test.pager_helpers;

using namespace plexdb;

PAGER_TEST_CASE("directory names outlive the pager", "[plexdb.directory]") {
    os::File file(os::file_tmp());
    os::File wal{os::file_tmp()};

    {
        Pager pager;
        co_await create_test_pager(pager, file, wal, 4096_u64);
        pager::WriteTx tx = co_await pager::begin_write(pager);
        REQUIRE_FALSE(co_await directory::find(tx.handle, "cql"));
        co_await directory::ensure(tx.handle);
        co_await directory::ensure(tx.handle);
        co_await directory::set(tx.handle, "cql", 7);
        co_await directory::set(tx.handle, "resp.db.0", 9);
        co_await directory::set(tx.handle, "cql", 11);
        co_await pager::commit(move(tx));
        co_await close_test_pager(pager);
    }

    Pager pager;
    co_await open_test_pager(pager, file, wal);
    {
        pager::ReadTx tx  = co_await pager::begin_read(pager);
        Optional<U64> cql = co_await directory::find(tx.handle, "cql");
        REQUIRE((cql && *cql == 11));
        Optional<U64> db = co_await directory::find(tx.handle, "resp.db.0");
        REQUIRE((db && *db == 9));
        REQUIRE_FALSE(co_await directory::find(tx.handle, "resp.db.1"));
        pager::end(tx);
    }
    {
        pager::WriteTx tx = co_await pager::begin_write(pager);
        REQUIRE(co_await directory::remove(tx.handle, "cql"));
        REQUIRE_FALSE(co_await directory::remove(tx.handle, "cql"));
        REQUIRE_FALSE(co_await directory::find(tx.handle, "cql"));
        co_await pager::commit(move(tx));
    }
    co_await close_test_pager(pager);
}
