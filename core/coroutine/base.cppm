module;
#include <coroutine>
#include <exception>

#include <plexdb/macros/macros.h>
#include <plexdb/support/tracy/tracy.hpp>

export module plexdb.coroutine:base;

import plexdb.base;
import plexdb.coroutine.debug;
import plexdb.coroutine.fiber;
import plexdb.debug;

namespace plexdb::coroutine::detail {
    // ========================================================================
    // Waiter
    //   One suspended coroutine's place in a WaiterList: a WaitQueue, or the ready queue once
    //   it has been woken. Lives in the suspended coroutine's frame.
    // ========================================================================
    struct WaiterList;

    struct Waiter {
        std::coroutine_handle<> handle{};
        Waiter*                 prev = nullptr;
        Waiter*                 next = nullptr;
        WaiterList*             list = nullptr;

        Waiter()                         = default;
        Waiter(const Waiter&)            = delete;
        Waiter& operator=(const Waiter&) = delete;
        ~Waiter();
    };

    // FIFO
    struct WaiterList {
        Waiter* head   = nullptr;
        Waiter* tail   = nullptr;
        U64     length = 0;
    };

    void    link_back(WaiterList& list, Waiter& waiter);
    void    unlink(Waiter& waiter);
    Waiter* unlink_front(WaiterList& list);

    // ========================================================================
    // Scheduler
    //   Waking a coroutine only queues it here; run_ready() resumes it later from the loop,
    //   never on the stack of whatever woke it. So a waker always finishes its own step first,
    //   and a woken coroutine may free whatever woke it.
    //
    //   One per thread. run() drives it; a job started while no run() is active stays queued
    //   for the next one
    // ========================================================================
    struct Scheduler {
        WaiterList ready;
        U64        unfinished_jobs = 0;
        bool       running         = false;
    };

    Scheduler& thread_scheduler();

    // whether an exception is destroying what is in scope, suspended coroutines included
    bool unwinding() noexcept;

    // Marks the thread's scheduler as driven by one run() for its lifetime.
    struct RunScope {
        Scheduler* scheduler;

        RunScope();
        RunScope(const RunScope&)            = delete;
        RunScope& operator=(const RunScope&) = delete;
        ~RunScope();
    };

    // Queues a suspended waiter to be resumed by the thread's scheduler.
    void schedule(Waiter& waiter);

    // Resumes queued coroutines, including ones they wake, until none is left. Returns whether
    // any ran.
    bool run_ready(Scheduler& s);

    // ========================================================================
    // Suspension
    //   Bookkeeping every suspension point shares: its waiter, plus the async stack and Tracy
    //   fiber hooks (see plexdb.coroutine.fiber). Awaiters built on it need nothing else
    // ========================================================================
    struct Suspension {
        Waiter waiter;

        [[no_unique_address]]
        Conditional<k_debug, debug::FrameLink, debug::EmptyFrame> saved_frame{};

        [[no_unique_address]]
        fiber::ParkedT parked{};
    };

    void suspend(Suspension& s, std::coroutine_handle<> h);
    void resumed(Suspension& s);

    struct [[nodiscard]] YieldAwaiter {
        Suspension suspension;

        bool await_ready() const noexcept {
            return false;
        }
        void await_suspend(std::coroutine_handle<> h) {
            suspend(suspension, h);
            schedule(suspension.waiter);
        }
        void await_resume() {
            resumed(suspension);
        }
    };
}

export namespace plexdb::coroutine {
    // co_await yield(): lets every other queued coroutine run first
    detail::YieldAwaiter yield();

    // whether a woken coroutine is still waiting to run on this thread
    bool has_ready();

    template<typename T = void>
    struct [[nodiscard]] Task;
}

namespace plexdb::coroutine::detail {
    // @note the frame stays suspended at its end, so ~Task frees it
    struct TaskFinalAwaiter {
        bool await_ready() noexcept {
            return false;
        }
        template<typename P>
        std::coroutine_handle<> await_suspend(std::coroutine_handle<P> h) noexcept {
            debug::pop_frame(h.promise().debug_frame);
            return fiber::finished(h.promise().continuation);
        }
        void await_resume() noexcept {
        }
    };

    template<typename T>
    struct TaskPromiseBase {
        std::coroutine_handle<> continuation{};
#ifdef PLEXDB_EXCEPTIONS
        std::exception_ptr exception;
#endif
        // @note zero bytes in release builds via [[no_unique_address]] + empty type.
        [[no_unique_address]]
        Conditional<k_debug, debug::Frame, debug::EmptyFrame> debug_frame;

        [[no_unique_address]]
        fiber::FrameStateT fiber_state;

        auto initial_suspend() noexcept {
            struct Awaiter {
                TaskPromiseBase& p;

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

        TaskFinalAwaiter final_suspend() noexcept {
            return {};
        }

        void unhandled_exception() {
#ifdef PLEXDB_EXCEPTIONS
            exception = std::current_exception();
#endif
            if constexpr (k_debug) {
                plexdb::debug::write_stderr("unhandled exception in coroutine\n");
                plexdb::debug::write_async_stack_stderr();
            }
        }

        void rethrow_if_failed() {
#ifdef PLEXDB_EXCEPTIONS
            if (exception) {
                std::rethrow_exception(exception);
            }
#endif
        }
    };

    template<typename T>
    struct TaskPromise : TaskPromiseBase<T> {
        Optional<T> result;

        // @note kept out of its caller, or the captured stack would not name the coroutine
        PLEXDB_DEBUG_X([[gnu::noinline]])
        Task<T> get_return_object() noexcept;
        void    return_value(T value) {
            result.emplace(move(value));
        }
    };

    template<>
    struct TaskPromise<void> : TaskPromiseBase<void> {
        PLEXDB_DEBUG_X([[gnu::noinline]])
        Task<void> get_return_object() noexcept;
        void       return_void() noexcept {
        }
    };

    struct Nothing {};

    // small results a Task can hold itself, without a coroutine
    template<typename T>
    concept Holdable = SameAs<T, void> || (TriviallyCopyable<T> && sizeof(T) <= 16);

    template<typename T>
    struct HeldResult {
        static constexpr bool has_value() noexcept {
            return false;
        }
    };
    template<Holdable T>
    struct HeldResult<T> : Optional<T> {
    };
    template<>
    struct HeldResult<void> : Optional<Nothing> {
    };
}

export namespace plexdb::coroutine {
    // ========================================================================
    // Task<T>
    //   the result of an asynchronous function: a suspended coroutine, whose frame it owns, or
    //   a small result that was there already, see finished_task()
    //   @note await it once and right away, or hand it to start(), when_all() or run(). A
    //   coroutine's body runs only then, a plain function returning a Task has run already
    // ========================================================================
    template<typename T>
    struct [[nodiscard]] Task {
        using promise_type = detail::TaskPromise<T>;

        bool await_ready() const noexcept {
            return held.has_value() || handle.done();
        }

        std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept {
            debug::push_frame(handle.promise().debug_frame);
            handle.promise().continuation = caller;
            fiber::awaited(handle.promise().fiber_state, true);
            return handle;
        }

        T await_resume() {
            if constexpr (SameAs<T, void>) {
                if (held.has_value()) {
                    return;
                }
            } else if constexpr (detail::Holdable<T>) {
                if (held.has_value()) {
                    return *held;
                }
            }
            fiber::await_returned(handle.promise().fiber_state);
            handle.promise().rethrow_if_failed();
            if constexpr (!SameAs<T, void>) {
                return move(handle.promise().result.value());
            }
        }

        explicit Task(detail::HeldResult<T> result) noexcept
            : held(result) {
        }
        Task(Task&& other) noexcept
            : held(other.held)
            , handle(other.handle) {
            other.handle = nullptr;
        }

        Task& operator=(Task&& other) noexcept {
            if (this != &other) {
                destroy();
                held         = other.held;
                handle       = other.handle;
                other.handle = nullptr;
            }
            return *this;
        }

        Task(const Task&)            = delete;
        Task& operator=(const Task&) = delete;
        ~Task() {
            destroy();
        }

    private:
        friend promise_type;
        template<detail::Holdable U>
            requires(!SameAs<U, void>)
        friend Optional<U> finished_result(const Task<U>& task);

        [[no_unique_address]]
        detail::HeldResult<T>               held;
        std::coroutine_handle<promise_type> handle;

        explicit Task(std::coroutine_handle<promise_type> h) noexcept
            : handle(h) {
        }
        void destroy() {
            if (handle) {
                handle.destroy();
                handle = nullptr;
            }
        }
    };

    template<typename T>
    Task<T> detail::TaskPromise<T>::get_return_object() noexcept {
        debug::capture_frame_from_stacktrace(this->debug_frame);
        auto h = std::coroutine_handle<detail::TaskPromise<T>>::from_promise(*this);
        fiber::created(this->fiber_state, h.address(), false);
        return Task<T>{h};
    }

    // ========================================================================
    // results without a coroutine
    //   For functions that rarely wait: a plain function returns finished_task() when it has the
    //   result, and calls a coroutine only when it has to wait
    // ========================================================================
    template<detail::Holdable T>
        requires(!SameAs<T, void>)
    Task<T> finished_task(T result) {
        detail::HeldResult<T> held;
        held.emplace(result);
        return Task<T>{held};
    }
    inline Task<> finished_task() {
        detail::HeldResult<void> held;
        held.emplace(detail::Nothing{});
        return Task<>{held};
    }

    // the result of `task` if it is there without a coroutine
    template<detail::Holdable T>
        requires(!SameAs<T, void>)
    Optional<T> finished_result(const Task<T>& task) {
        return task.held;
    }

    // a task for fn(result of `task`), @note calls fn right away if `task` is finished
    template<detail::Holdable T, typename Fn>
        requires(!SameAs<T, void>)
    auto map_result(Task<T> task, Fn fn) -> Task<decltype(fn(declval<T>()))> {
        using U = decltype(fn(declval<T>()));
        if (task.await_ready()) {
            return finished_task<U>(fn(task.await_resume()));
        }
        return [](Task<T> task, Fn fn) -> Task<U> {
            co_return fn(co_await task);
        }(move(task), move(fn));
    }
}
