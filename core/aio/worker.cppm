module;
#include <coroutine>
#include <new>

export module plexdb.aio.worker;

import plexdb.aio;
import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.os;
import plexdb.threads;

using namespace plexdb;

namespace plexdb::aio::detail {
    // @note lives in the frame of the coroutine that waits for it
    struct Work {
        void (*run)(Work*) = nullptr; // on the worker
        coroutine::WaitQueue finished;
        bool                 returned = false; // the worker no longer uses it
    };

    template<typename T>
    struct TypedWork {
        Work             work;
        AutoFunctor<T()> fn;
        Optional<T>      result;
    };

    // @note `work` comes first in a TypedWork, so a pointer to one is a pointer to the other
    template<typename T>
    void run_typed(Work* work) {
        static_assert(__builtin_offsetof(TypedWork<T>, work) == 0);
        auto* typed = reinterpret_cast<TypedWork<T>*>(work);
        typed->result.emplace(typed->fn());
    }
}

export namespace plexdb::aio {
    // Runs functions one at a time, in the order given, on a thread of its own: for work that would
    // hold up the event loop.
    // @note non-movable: the thread and the consumer point at it. No coroutine may be waiting for
    // it when it is destroyed
    struct Worker {
        os::Notifier                finished_some;
        os::Handle                  mutex; // guards the next three
        DynamicArray<detail::Work*> queued;
        DynamicArray<detail::Work*> finished;
        bool                        stopping = false;
        threads::Semaphore          available;
        EventConsumer               consumer;
        threads::Thread             thread;

        explicit Worker(os::Poll& poll);
        ~Worker();
        Worker(const Worker&)            = delete;
        Worker& operator=(const Worker&) = delete;
    };
}

namespace plexdb::aio::detail {
    void submit(Worker& worker, Work* work);
    // joins the thread if it may still use `work`, @note the worker then runs nothing more
    void withdraw(Worker& worker, Work* work);

    struct Submitted {
        Worker& worker;
        Work*   work;

        Submitted(Worker& in_worker, Work* in_work)
            : worker(in_worker)
            , work(in_work) {
            submit(worker, work);
        }
        Submitted(const Submitted&)            = delete;
        Submitted& operator=(const Submitted&) = delete;
        ~Submitted() {
            withdraw(worker, work);
        }
    };
}

export namespace plexdb::aio {
    // `fn()` on the worker, or right here without one
    template<typename T>
    coroutine::Task<T> run_on(Worker* worker, AutoFunctor<T()> fn) {
        if (worker == nullptr) {
            co_return fn();
        }
        detail::TypedWork<T> typed{
            .work   = {.run = &detail::run_typed<T>, .finished = {}},
            .fn     = move(fn),
            .result = {},
        };
        detail::Submitted submitted{*worker, &typed.work};
        co_await coroutine::wait(typed.work.finished);
        assert_true_always(typed.work.returned, "the worker stopped before it ran this");
        co_return move(*typed.result);
    }
}
