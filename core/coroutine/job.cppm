module;
#include <coroutine>
#include <exception>

#include <plexdb/macros/macros.h>

export module plexdb.coroutine.job;

import plexdb.base;
import plexdb.coroutine.base;
import plexdb.coroutine.fiber;
import plexdb.coroutine.sync;

export namespace plexdb::coroutine {
    struct Job;
    struct JobSet;

    // ========================================================================
    // JobFrame
    //   Runs a started task as its own root: scheduled when started, then reports to its
    //   owner once the task has finished and its frame is parked at its end.
    // ========================================================================
    struct JobFrame {
        struct promise_type {
            Job*          job      = nullptr;
            JobSet*       set      = nullptr;
            promise_type* set_prev = nullptr;
            promise_type* set_next = nullptr;
            Waiter        start;
#ifdef PLEXDB_EXCEPTIONS
            std::exception_ptr exception;
#endif
            [[no_unique_address]]
            fiber::FrameStateT fiber_state;

            JobFrame get_return_object() noexcept;

            auto initial_suspend() noexcept {
                struct Awaiter {
                    promise_type& p;

                    bool await_ready() const noexcept {
                        return false;
                    }
                    void await_suspend(std::coroutine_handle<>) const noexcept {
                    }
                    void await_resume() const noexcept {
                        fiber::started(p.fiber_state);
                    }
                };
                return Awaiter{*this};
            }

            struct FinalAwaiter {
                bool await_ready() noexcept {
                    return false;
                }
                std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> h) noexcept;
                void                    await_resume() noexcept {
                }
            };
            FinalAwaiter final_suspend() noexcept {
                return {};
            }

            void return_void() noexcept {
            }
            void unhandled_exception() noexcept;
        };

        std::coroutine_handle<promise_type> handle;
    };

    // ========================================================================
    // Job
    //   Owns at most one started task, which runs on its own, scheduled rather than run
    //   inside start(). join() waits for it and frees it; a joiner is woken through the
    //   scheduler, so it runs once the task's frame is parked at its end and may free the
    //   task's owner.
    //
    //   @note never cancel() or ~Job a job from inside its own task
    //   @note movable only while not running: the task points back at it
    // ========================================================================
    struct Job {
        std::coroutine_handle<JobFrame::promise_type> frame{};
        WaitQueue                                     done;

        Job() = default;
        Job(Job&& other);
        Job& operator=(Job&& other);
        Job(const Job&)            = delete;
        Job& operator=(const Job&) = delete;
        // asserts it is not running: join() or cancel() it first
        ~Job();
    };

    void   start(Job& job, Task<> task);
    bool   running(const Job& job);
    Task<> join(Job& job);
    // destroys the task wherever it is suspended
    void cancel(Job& job);

    // ========================================================================
    // JobSet
    //   Any number of started tasks. Each frees itself when it finishes, so the set only
    //   counts what is still running. `changed` is woken whenever one finishes.
    //   Destroying the set cancels whatever is still running.
    //   @note never cancel_all() or ~JobSet from inside one of its own tasks
    // ========================================================================
    struct JobSet {
        JobFrame::promise_type* head  = nullptr;
        U64                     count = 0;
        WaitQueue               changed;
#ifdef PLEXDB_EXCEPTIONS
        std::exception_ptr exception; // the first a task threw
#endif

        JobSet()                         = default;
        JobSet(const JobSet&)            = delete;
        JobSet& operator=(const JobSet&) = delete;
        ~JobSet();
    };

    void spawn(JobSet& set, Task<> task);
    // rethrows the first exception a task threw
    Task<> join_all(JobSet& set);
    void   cancel_all(JobSet& set);

    // ========================================================================
    // when_all
    //   Runs fn(item) for every item at once and waits for all of them.
    // ========================================================================
    template<typename Item, typename Fn>
    Task<> when_all(TArrayView<Item> items, Fn&& fn) {
        JobSet set;
        for (Item& item : items) {
            spawn(set, fn(item));
        }
        co_await join_all(set);
    }

    // ========================================================================
    // run
    //   The bridge from synchronous code into coroutines: runs `task` as the root job on a
    //   fresh scheduler and returns its result once it finishes. Call it from plain code,
    //   never from inside a coroutine.
    //
    //   Block: bool() — called when no coroutine is ready and the root has not finished.
    //   Wait for something that wakes a coroutine and return true, or return false when
    //   nothing can, which asserts. The default waits on nothing.
    //
    //   Other jobs may still be running once the root finishes; their owners join or cancel
    //   them, and wakes still queued wait for the next run() on this thread.
    // ========================================================================
    template<typename T>
    Task<> store_result(Task<T> task, Optional<T>* out) {
        out->emplace(co_await task);
    }

    void finish_root(Job& root);

    template<typename Block>
    void run_root(Scheduler& s, Job& root, Block& block) {
        while (true) {
            run_ready(s);
            if (!running(root)) {
                break;
            }
            assert_true_always(block(), "coroutine::run: the root task waits on nothing that can wake it");
        }
        finish_root(root);
    }

    struct NoBlock {
        bool operator()() const noexcept {
            return false;
        }
    };

    template<typename T, typename Block = NoBlock>
    T run(Task<T> task, Block block = {}) {
        RunScope    scope;
        Scheduler&  s = *scope.scheduler;
        Optional<T> result;
        Job         root;
        start(root, store_result(move(task), &result));
        run_root(s, root, block);
        return move(result.value());
    }

    template<typename Block = NoBlock>
    void run(Task<> task, Block block = {}) {
        RunScope   scope;
        Scheduler& s = *scope.scheduler;
        Job        root;
        start(root, move(task));
        run_root(s, root, block);
    }
}
