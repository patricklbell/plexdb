#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.btree;
import plexdb.coroutine;

import keyvalue.engine;

using namespace plexdb;
using namespace keyvalue;

namespace {
    template<typename T>
    T run(coroutine::Task<T> task) {
        task.resume();
        REQUIRE(task.done());
        return move(task.value());
    }
    void run(coroutine::Task<> task) {
        task.resume();
        REQUIRE(task.done());
    }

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
