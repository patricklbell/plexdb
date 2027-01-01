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
    // @note everything but what `run` touches belongs to the event loop's thread
    struct Work {
        void (*run)(Work*)      = nullptr;
        void (*destroy)(Work*)  = nullptr;
        coroutine::Waker waker  = {};
        bool             done   = false;
        bool             unused = false; // the coroutine waiting for it is gone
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

    template<typename T>
    void destroy_typed(Work* work) {
        auto* typed = reinterpret_cast<TypedWork<T>*>(work);
        typed->~TypedWork<T>();
        os::deallocate(typed, sizeof(*typed));
    }

    // destroys the work once neither the worker nor the coroutine needs it
    struct WorkUse {
        Work* work;

        explicit WorkUse(Work* in)
            : work(in) {
        }
        ~WorkUse() {
            work->unused = true;
            if (work->done) {
                work->destroy(work);
            }
        }
        WorkUse(const WorkUse&)            = delete;
        WorkUse& operator=(const WorkUse&) = delete;
    };
}

export namespace plexdb::aio {
    // Runs functions one at a time, in the order given, on a thread of its own: for work that would
    // hold up the event loop.
    // @note non-movable: the thread and the consumer point at it. Coroutines waiting for it must be
    // destroyed first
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
}

export namespace plexdb::aio {
    // `fn()` on the worker, or right here without one
    // @note `fn` must own what it uses: it runs on even if the coroutine is destroyed
    template<typename T>
    coroutine::Task<T> run_on(Worker* worker, AutoFunctor<T()> fn) {
        if (worker == nullptr) {
            co_return fn();
        }
        using Typed = detail::TypedWork<T>;
        auto* typed = new (os::allocate_zero(sizeof(Typed))) Typed{
            .work   = {.run = &detail::run_typed<T>, .destroy = &detail::destroy_typed<T>},
            .fn     = move(fn),
            .result = {},
        };
        detail::Work*   work = &typed->work;
        detail::WorkUse use{work};
        detail::submit(*worker, work);
        co_await coroutine::Awaitable{
            [work](coroutine::Waker w) { work->waker = w; },
            []() {},
            [work]() {
                work->waker = {};
            }
        };
        co_return move(*typed->result);
    }
}
