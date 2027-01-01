module;
#include <coroutine>
#include <new>

export module plexdb.thread_worker;

import plexdb.aio;
import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.os;
import plexdb.threads;

using namespace plexdb;

export namespace plexdb {
    struct ThreadWorker;
}

namespace plexdb::thread_worker {
    // @note lives in the frame of the coroutine that waits for it
    struct Work {
        void (*run)(Work*) = nullptr; // on the thread
        coroutine::WaitQueue finished;
        bool                 returned = false; // the thread no longer uses it
    };

    template<typename Fn>
    struct TypedWork : Work {
        Fn                                   fn;
        Optional<decltype(declval<Fn&>()())> result;

        explicit TypedWork(Fn in_fn)
            : fn(move(in_fn)) {
            run = [](Work* work) {
                auto* typed = static_cast<TypedWork*>(work);
                typed->result.emplace(typed->fn());
            };
        }
    };

    void submit(ThreadWorker& worker, Work* work);
    // joins the thread if it may still use `work`, @note the worker then runs nothing more
    void withdraw(ThreadWorker& worker, Work* work);

    struct Submitted {
        ThreadWorker& worker;
        Work*         work;

        Submitted(ThreadWorker& in_worker, Work* in_work)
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

export namespace plexdb {
    // Runs functions one at a time, in the order given, on a thread of its own: for work that would
    // hold up the event loop.
    // @note non-movable: the thread and the consumer point at it. No coroutine may be waiting for
    // it when it is destroyed
    struct ThreadWorker {
        os::Notifier                       finished_some;
        os::Handle                         mutex; // guards the next three
        DynamicArray<thread_worker::Work*> queued;
        DynamicArray<thread_worker::Work*> finished;
        bool                               stopping = false;
        threads::Semaphore                 available;
        aio::EventConsumer                 consumer; // for the event loop its callers run on
        threads::Thread                    thread;

        explicit ThreadWorker(os::Poll& poll);
        ~ThreadWorker();
        ThreadWorker(const ThreadWorker&)            = delete;
        ThreadWorker& operator=(const ThreadWorker&) = delete;
    };
}

export namespace plexdb::thread_worker {
    // the result of `fn()`, called on the worker's thread. The caller suspends meanwhile
    template<typename Fn>
    auto run_on(ThreadWorker& worker, Fn fn) -> coroutine::Task<decltype(fn())> {
        TypedWork<Fn> work{move(fn)};
        Submitted     submitted{worker, &work};
        co_await coroutine::wait(work.finished);
        assert_true_always(work.returned, "the worker stopped before it ran this");
        co_return move(*work.result);
    }
}
