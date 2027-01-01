#include <catch2/catch_test_macros.hpp>

#include <coroutine>

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.test.pager_helpers;

import cql.native.request_slots;

using namespace plexdb;
using namespace cql::native;

namespace {
    // requests that hold their slot until `end` is woken
    struct Requests {
        RequestSlots         slots;
        DynamicArray<U64>    started;
        coroutine::WaitQueue end;
        coroutine::JobSet    jobs;
    };

    coroutine::Task<> request(Requests& r, U64 id) {
        RequestSlot slot = co_await take_slot(r.slots);
        push_back(r.started, id);
        co_await coroutine::wait(r.end);
    }
}

TEST_CASE("slots go to the requests in the order they came", "[cql.native][request_slots]") {
    Requests r;
    r.slots.limit = 2;
    coroutine::run([](Requests& r) -> coroutine::Task<> {
        for (U64 i = 0; i < 5; i++) {
            coroutine::start(r.jobs, request(r, i));
        }
        co_await settle();
        CHECK(r.started.length == 2);
        // it comes last, although it asks right after a slot was given back
        coroutine::wake_one(r.end);
        co_await coroutine::yield();
        coroutine::start(r.jobs, request(r, 5));
        for (U64 ended = 1; ended < 6; ended++) {
            co_await settle();
            CHECK(r.started.length == min(ended + 2, 6_u64));
            CHECK(r.slots.taken == min(6 - ended, 2_u64));
            coroutine::wake_one(r.end);
        }
        co_await coroutine::join(r.jobs);
    }(r));
    for (U64 i = 0; i < r.started.length; i++) {
        CHECK(r.started[i] == i);
    }
    CHECK(r.slots.taken == 0);
}

TEST_CASE("a stalled request lends its slot until it goes on", "[cql.native][request_slots]") {
    Requests r;
    r.slots.limit = 1;
    coroutine::run([](Requests& r) -> coroutine::Task<> {
        for (U64 i = 0; i < 3; i++) {
            coroutine::start(r.jobs, request(r, i));
        }
        co_await settle();
        CHECK(r.started.length == 1);
        {
            StalledRequest stalled{r.slots};
            co_await settle();
            CHECK(r.started.length == 2);
        }
        // two run now, so the next has to wait for both
        coroutine::wake_one(r.end);
        co_await settle();
        CHECK(r.started.length == 2);
        coroutine::wake_one(r.end);
        co_await settle();
        CHECK(r.started.length == 3);
        coroutine::wake_one(r.end);
        co_await coroutine::join(r.jobs);
    }(r));
    CHECK(r.slots.taken == 0);
}
