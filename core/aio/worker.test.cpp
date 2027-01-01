#include <catch2/catch_test_macros.hpp>
#include <atomic>
#include <coroutine>

import plexdb.aio;
import plexdb.aio.worker;
import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.os;
import plexdb.threads;

using namespace plexdb;

namespace {
    coroutine::Task<U64> square(aio::Worker* worker, U64 v) {
        co_return co_await aio::run_on<U64>(worker, AutoFunctor<U64()>{[v] {
                                                return v * v;
                                            }});
    }

    coroutine::Task<> square_all(aio::Worker* worker, DynamicArray<U64>& out) {
        coroutine::JobSet jobs;
        for (U64 i = 0; i < 50; i++) {
            coroutine::spawn(jobs, [](aio::Worker* w, U64 v, DynamicArray<U64>* results) -> coroutine::Task<> {
                push_back(*results, co_await square(w, v));
            }(worker, i, &out));
        }
        co_await coroutine::join_all(jobs);
    }

    coroutine::Task<> cancel_while_it_runs(aio::Worker* worker, threads::Semaphore& started, threads::Semaphore& finish) {
        coroutine::Job waiting;
        coroutine::start(waiting, [](aio::Worker* w, threads::Semaphore* s, threads::Semaphore* f) -> coroutine::Task<> {
            co_await aio::run_on<U64>(w, AutoFunctor<U64()>{[s, f] {
                                          s->signal();
                                          f->wait();
                                          return U64(0);
                                      }});
        }(worker, &started, &finish));
        co_await coroutine::yield();
        started.wait();
        coroutine::dangerously_cancel(waiting);
        finish.signal();
        // the worker goes on to the next work
        CHECK(co_await square(worker, 5) == 25);
    }
}

TEST_CASE("a worker runs functions in order and returns their results", "[plexdb.aio][worker]") {
    os::Poll          poll{};
    aio::Worker       worker{poll};
    DynamicArray<U64> squares;
    aio::run(poll, square_all(&worker, squares), worker.consumer);
    REQUIRE(squares.length == 50);
    for (U64 i = 0; i < squares.length; i++) {
        CHECK(squares[i] == i * i);
    }
}

TEST_CASE("a coroutine may be destroyed while its work runs or waits on a worker", "[plexdb.aio][worker]") {
    threads::Semaphore started;
    threads::Semaphore finish;
    os::Poll           poll{};
    aio::Worker        worker{poll};
    aio::run(poll, cancel_while_it_runs(&worker, started, finish), worker.consumer);
}
