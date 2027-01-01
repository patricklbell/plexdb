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
            coroutine::start(jobs, [](aio::Worker* w, U64 v, DynamicArray<U64>* results) -> coroutine::Task<> {
                push_back(*results, co_await square(w, v));
            }(worker, i, &out));
        }
        co_await coroutine::join(jobs);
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
