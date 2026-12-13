#include <catch2/catch_test_macros.hpp>
#include <coroutine>

#include <plexdb/test_macros/test_macros.h>

import plexdb.base;
import plexdb.btree;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.os;
import plexdb.pager;
import plexdb.test.pager_helpers;

import keyvalue.engine;

using namespace plexdb;
using namespace keyvalue;

namespace {
    using coroutine::run;

    engine::ExecutionResult exec(engine::InMemoryEngine& e, Statement stmt) {
        return run(engine::execute(e, stmt));
    }

    Statement get(String8 key) {
        return Statement{Get{.key = AutoString8(key)}};
    }
    Statement set(String8 key, String8 value) {
        return Statement{
            Set{.key = AutoString8(key), .value = AutoString8(value), .nx = false, .xx = false}
        };
    }
}

TEST_CASE("keys whose hashes collide stay separate", "[keyvalue.engine]") {
    engine::InMemoryEngine e{};
    REQUIRE(exec(e, set("a", "1")).status == engine::ExecutionStatus::Ok);

    // another key stored under "a"'s hash, as a colliding key would be
    U64 other = run(engine::alloc_blob(e));
    run(engine::write_entry(e, other, "other", "2"));
    run(btree::tinsert(e.index, engine::IndexKey{hash("a"), other}, other));

    CHECK(exec(e, get("a")).str == "1");
    CHECK(exec(e, set("a", "3")).status == engine::ExecutionStatus::Ok);
    CHECK(exec(e, get("a")).str == "3");
    CHECK(run(engine::read_value(e, other)) == "2");

    Del del{};
    push_back(del.keys, AutoString8("a"));
    CHECK(exec(e, Statement{move(del)}).integer == 1);
    CHECK(exec(e, get("a")).status == engine::ExecutionStatus::NotFound);
    CHECK(exec(e, Statement{DbSize{}}).integer == 1);
}

PAGER_TEST_CASE("a paged database outlives its pager", "[keyvalue.engine]") {
    os::File file(os::file_tmp());
    os::File wal{os::file_tmp()};
    {
        Pager pager;
        co_await create_test_pager(pager, file, wal, 4096_u64);
        engine::PagedEngine e{};
        co_await engine::open(e, pager);
        REQUIRE((co_await engine::execute(e, set("a", "1"))).status == engine::ExecutionStatus::Ok);
        co_await close_test_pager(pager);
    }
    Pager pager;
    co_await open_test_pager(pager, file, wal);
    engine::PagedEngine e{};
    co_await engine::open(e, pager);
    REQUIRE((co_await engine::execute(e, get("a"))).str == "1");
    co_await close_test_pager(pager);
}
