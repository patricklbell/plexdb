module;
#include <coroutine>
#include <new>

export module plexdb.thread_worker;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.event_loop;
import plexdb.os;
import plexdb.threads;

using namespace plexdb;

export namespace plexdb {
    struct ThreadWorker;
}

namespace plexdb::thread_worker {
    // a function given to the worker, @note lives in the frame of the coroutine that waits for it
    struct Work {
        void (*run)(Work*) = nullptr; // called on the worker's thread
        coroutine::WaitQueue finished;
        bool                 returned = false; // run() has returned, so the thread no longer uses this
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

    // Hands `work` to the worker, and takes it back when destroyed. Work the thread may still be
    // using can only be taken back by stopping the worker for good
    struct Submitted {
        ThreadWorker& worker;
        Work*         work;

        Submitted(ThreadWorker& worker, Work* work);
        Submitted(const Submitted&)            = delete;
        Submitted& operator=(const Submitted&) = delete;
        ~Submitted();
    };
}

export namespace plexdb {
    // Runs functions one at a time, in the order given, on a thread of its own: for work that would
    // hold up the event loop.
    // @note non-movable: its thread and watcher point at it. No coroutine may still wait for it when
    // it is destroyed
    struct ThreadWorker {
        os::Handle                         mutex;    // held to use queued, finished and stopping
        DynamicArray<thread_worker::Work*> queued;   // not yet run
        DynamicArray<thread_worker::Work*> finished; // run, their coroutines not yet woken
        bool                               stopping = false;
        threads::Semaphore                 available;     // signalled once for each queued, and to stop
        os::Notifier                       finished_some; // signalled after adding to finished
        EventWatcher                       watcher;       // watches finished_some while work is submitted
        U64                                submitted = 0;
        threads::Thread                    thread;

        explicit ThreadWorker(EventLoop& loop);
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
