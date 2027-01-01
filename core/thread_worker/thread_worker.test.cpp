#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <atomic>
#include <coroutine>
#include <stdexcept>
#include <string>

import plexdb.event_loop;
import plexdb.thread_worker;
import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.os;
import plexdb.threads;
import plexdb.test.throwing_asserts;

using namespace plexdb;

namespace {
    coroutine::Task<U64> square(ThreadWorker* worker, U64 v) {
        co_return co_await thread_worker::run_on(*worker, [v] {
            return v * v;
        });
    }

    coroutine::Task<> square_all(ThreadWorker* worker, DynamicArray<U64>& out) {
        coroutine::JobSet jobs;
        for (U64 i = 0; i < 50; i++) {
            coroutine::start(jobs, [](ThreadWorker* w, U64 v, DynamicArray<U64>* results) -> coroutine::Task<> {
                push_back(*results, co_await square(w, v));
            }(worker, i, &out));
        }
        co_await coroutine::join(jobs);
    }
}

TEST_CASE("a worker runs functions in order and returns their results", "[plexdb.thread_worker]") {
    EventLoop         loop;
    ThreadWorker      worker{loop};
    DynamicArray<U64> squares;
    event_loop::run(loop, square_all(&worker, squares));
    REQUIRE(squares.length == 50);
    for (U64 i = 0; i < squares.length; i++) {
        CHECK(squares[i] == i * i);
    }
}

TEST_CASE("an exception waits for what the worker is running and drops what is queued", "[plexdb.thread_worker]") {
    EventLoop          loop;
    ThreadWorker       worker{loop};
    threads::Semaphore running{0};
    std::atomic<U64>   ran    = 0;
    auto               slowly = [&]() -> coroutine::Task<> {
        co_await thread_worker::run_on(worker, [&] {
            running.signal();
            os::sleep_ms(50);
            return ++ran;
        });
    };
    auto fails = [&]() -> coroutine::Task<> {
        coroutine::JobSet jobs;
        coroutine::start(jobs, slowly());
        coroutine::start(jobs, slowly());
        co_await coroutine::yield();
        running.wait();
        throw std::runtime_error("stop");
    };
    CHECK_THROWS_AS(event_loop::run(loop, fails()), std::runtime_error);
    CHECK(ran == 1);
}

TEST_CASE("work queued on a worker that stops fails, and so does work given to it later", "[plexdb.thread_worker]") {
    EventLoop          loop;
    ThreadWorker       worker{loop};
    threads::Semaphore running{0};
    auto               blocks = [&]() -> coroutine::Task<> {
        co_await thread_worker::run_on(worker, [&] {
            running.signal();
            os::sleep_ms(50);
            return 1_u64;
        });
    };
    auto fails = [&]() -> coroutine::Task<> {
        coroutine::JobSet jobs;
        coroutine::start(jobs, blocks());
        co_await coroutine::yield();
        co_await coroutine::yield(); // the other job queues its work
        running.wait();
        throw std::runtime_error("stop");
    };
    bool stopped = false;
    auto body    = [&](bool later) -> coroutine::Task<> {
        coroutine::JobSet first;
        coroutine::JobSet others;
        coroutine::start(first, fails());
        co_await coroutine::yield();
        if (!later) {
            coroutine::start(others, [](ThreadWorker* w) -> coroutine::Task<> {
                co_await square(w, 3);
            }(&worker));
        }
        try {
            co_await coroutine::join(first);
        } catch (const std::runtime_error&) {
            stopped = true;
        }
        if (later) {
            co_await square(&worker, 3);
        }
        co_await coroutine::join(others);
    };
    bool        later  = GENERATE(false, true);
    std::string reason = "nothing failed";
    {
        ThrowingAsserts throwing;
        try {
            event_loop::run(loop, body(later));
        } catch (const AssertFailed& failed) {
            reason = failed.message;
        }
    }
    CHECK(stopped);
    CHECK(reason == (later ? "work given to a worker that has stopped" : "the worker stopped before it ran this"));
}

#if PLEXDB_DEBUG
TEST_CASE("an idle worker does not hide that nothing can wake a coroutine", "[plexdb.thread_worker]") {
    ThrowingAsserts      asserts;
    EventLoop            loop;
    ThreadWorker         worker{loop};
    coroutine::WaitQueue queue;
    auto                 waits = [&]() -> coroutine::Task<> {
        co_await square(&worker, 3);
        co_await coroutine::wait(queue);
    };
    CHECK_THROWS_AS(event_loop::run(loop, waits()), AssertFailed);
}
#endif
