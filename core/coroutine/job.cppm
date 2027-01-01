module;
#include <coroutine>
#include <exception>

#include <plexdb/macros/macros.h>

export module plexdb.coroutine:job;

import plexdb.base;
import :base;
import plexdb.coroutine.fiber;
import :sync;

export namespace plexdb::coroutine {
    struct JobSet;
}

namespace plexdb::coroutine::detail {
    // ========================================================================
    // JobFrame
    //   the outermost coroutine of a job: awaits the task, then leaves its set and frees itself
    // ========================================================================
    struct JobFrame {
        struct promise_type {
            JobSet* set = nullptr;
            Waiter  start;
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
}

export namespace plexdb::coroutine {
    // ========================================================================
    // JobSet
    //   Jobs: tasks that run on their own, next to the coroutine that started them. Each is
    //   scheduled rather than run inside start(), and frees itself when it finishes, so the
    //   set only counts what is still running.
    //   @invariant a job runs to its end. To end one early, make what it waits for fail or
    //   finish, as tcp does with the receives and sends of a closed connection
    //   @note movable only while empty: its jobs point back at it
    // ========================================================================
    struct JobSet {
        U64       count = 0;
        WaitQueue changed; // woken whenever a job finishes
#ifdef PLEXDB_EXCEPTIONS
        std::exception_ptr exception; // the first a job threw, until join()
#endif

        JobSet() = default;
        JobSet(JobSet&& other);
        JobSet& operator=(JobSet&& other);
        JobSet(const JobSet&)            = delete;
        JobSet& operator=(const JobSet&) = delete;
        // asserts that none is running: join() them first
        ~JobSet();
    };

    void start(JobSet& jobs, Task<> task);
    bool running(const JobSet& jobs);
    // waits until none is running, then rethrows the first exception one threw
    Task<> join(JobSet& jobs);
}

namespace plexdb::coroutine::detail {
    void rethrow_failure(JobSet& jobs);

    template<typename T>
    Task<> store_result(Task<T> task, Optional<T>* out) {
        out->emplace(co_await task);
    }

    template<typename A, typename B>
    Task<Pair<A, B>> when_both(Task<A> a, Task<B> b) {
        Optional<A> first;
        Optional<B> second;
        JobSet      jobs;
        start(jobs, store_result(move(a), &first));
        start(jobs, store_result(move(b), &second));
        co_await join(jobs);
        co_return Pair<A, B>{move(*first), move(*second)};
    }
}

export namespace plexdb::coroutine {
    // ========================================================================
    // when_all
    //   Runs tasks at once and waits for every one of them, then rethrows the first exception
    //   one threw. Only for independent tasks: they interleave wherever they suspend
    // ========================================================================
    // runs fn(item) for every item, @note the items must not move meanwhile
    template<typename Item, typename Fn>
    Task<> when_all(TArrayView<Item> items, Fn fn) {
        JobSet jobs;
        for (Item& item : items) {
            start(jobs, fn(item));
        }
        co_await join(jobs);
    }

    template<SameAs<Task<>>... Tasks>
        requires(sizeof...(Tasks) >= 2)
    Task<> when_all(Tasks... tasks) {
        JobSet jobs;
        (start(jobs, move(tasks)), ...);
        co_await join(jobs);
    }

    // auto [a, b] = co_await when_all(read_a(), read_b());
    template<typename A, typename B>
        requires(!SameAs<A, void> && !SameAs<B, void>)
    Task<Pair<A, B>> when_all(Task<A> a, Task<B> b) {
        return detail::when_both(move(a), move(b));
    }
}

namespace plexdb::coroutine::detail {
    // An exception that leaves run() is like a process that stops: what was running never runs
    // again, and leaks.
    struct MainJob {
        Scheduler& scheduler;
        JobSet     jobs;
        bool       finished = false;

        explicit MainJob(Scheduler& s);
        MainJob(const MainJob&)            = delete;
        MainJob& operator=(const MainJob&) = delete;
        ~MainJob();
    };

    template<typename Block>
    void run_main(Scheduler& s, Task<> task, Block& block) {
        MainJob main{s};
        start(main.jobs, move(task));
        while (true) {
            run_ready(s);
            if (!running(main.jobs)) {
                break;
            }
            assert_true_always(block(), "coroutine::run: the main task waits on nothing that can wake it");
        }
        rethrow_failure(main.jobs);
        main.finished = true;
        assert_true(s.unfinished_jobs == 0, "coroutine::run: the main task ended before a job: join it first");
    }

    struct NoBlock {
        bool operator()() const noexcept {
            return false;
        }
    };
}

export namespace plexdb::coroutine {
    // ========================================================================
    // run
    //   runs `task`, the main task, on this thread's scheduler and returns its result
    //   @precondition not called from inside a coroutine
    //   @invariant no job outlives it: the main task joins every job before it ends
    //
    //   Block: bool(), called when no coroutine is ready, waits for something that wakes one
    //   and returns true, or false when nothing can (asserts)
    // ========================================================================
    template<typename T, typename Block = detail::NoBlock>
    T run(Task<T> task, Block block = {}) {
        detail::RunScope scope;
        if constexpr (SameAs<T, void>) {
            detail::run_main(*scope.scheduler, move(task), block);
        } else {
            Optional<T> result;
            detail::run_main(*scope.scheduler, detail::store_result(move(task), &result), block);
            return move(result.value());
        }
    }
}
