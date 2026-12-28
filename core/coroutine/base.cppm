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
    //   it has been woken. Lives in the suspended coroutine's frame, so destroying the frame
    //   takes it off whichever list holds it.
    // ========================================================================
    struct WaiterList;

    struct Waiter {
        std::coroutine_handle<> handle{};
        Waiter*                 prev  = nullptr;
        Waiter*                 next  = nullptr;
        WaiterList*             list  = nullptr;
        bool                    woken = false;
        // woken alone (wake_one, a lock handoff): if destroyed before it runs, it passes the
        // wake on so none is lost
        bool pass_on = false;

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
    //   One per thread. run() drives it; a wake while no run() is active stays queued for the
    //   next one, and a frame destroyed meanwhile leaves the queue
    // ========================================================================
    struct Scheduler {
        WaiterList ready;
        bool       running = false;
    };

    Scheduler& thread_scheduler();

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
    //   fiber hooks (see plexdb.coroutine.fiber). Awaiters built on it need nothing else.
    // ========================================================================
    struct Suspension {
        Waiter waiter;
        bool   resumed = false;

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
    // ========================================================================
    // Waker
    //   held by an event source for one suspended coroutine, wake() queues it and empties the waker
    // ========================================================================
    struct Waker {
        detail::Waiter* waiter = nullptr;

        explicit operator bool() const noexcept {
            return waiter != nullptr;
        }
    };

    void wake(Waker& w);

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

        Task<T> get_return_object() noexcept;
        void    return_value(T value) {
            result.emplace(move(value));
        }
    };

    template<>
    struct TaskPromise<void> : TaskPromiseBase<void> {
        Task<void> get_return_object() noexcept;
        void       return_void() noexcept {
        }
    };

    struct NoOp {
        void operator()() const noexcept {
        }
    };
}

export namespace plexdb::coroutine {
    // ========================================================================
    // Task<T>
    //   return type of a coroutine producing T, owns the frame
    //   @note lazy, the body runs once co_awaited or handed to a Job, JobSet, when_all() or run()
    // ========================================================================
    template<typename T>
    struct [[nodiscard]] Task {
        using promise_type = detail::TaskPromise<T>;

        bool await_ready() const noexcept {
            return handle.done();
        }

        std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept {
            debug::push_frame(handle.promise().debug_frame);
            handle.promise().continuation = caller;
            fiber::awaited(handle.promise().fiber_state, true);
            return handle;
        }

        T await_resume() {
            fiber::await_returned(handle.promise().fiber_state);
            handle.promise().rethrow_if_failed();
            if constexpr (!SameAs<T, void>) {
                return move(handle.promise().result.value());
            }
        }

        Task(Task&& other) noexcept
            : handle(other.handle) {
            other.handle = nullptr;
        }

        Task& operator=(Task&& other) noexcept {
            if (this != &other) {
                destroy();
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

        std::coroutine_handle<promise_type> handle;
        explicit Task(std::coroutine_handle<promise_type> h) noexcept
            : handle(h) {
        }
        void destroy() {
            if (handle) {
                fiber::destroy(handle);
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
    // ValueTask<T>
    //   A value, or the Task that produces it. For functions that rarely wait: they are plain
    //   functions which return the value, or call a coroutine when they have to wait, so the
    //   common case has no coroutine frame.
    //   @note not lazy, the function has already run up to its first wait
    // ========================================================================
    template<typename T>
    struct [[nodiscard]] ValueTask {
        Optional<T>       value;
        Optional<Task<T>> task;

        ValueTask(T v)
            : value(move(v)) {
        }
        ValueTask(Task<T> t)
            : task(move(t)) {
        }

        bool await_ready() const noexcept {
            return value.has_value();
        }
        std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept {
            return task->await_suspend(caller);
        }
        T await_resume() {
            return value.has_value() ? move(*value) : task->await_resume();
        }
    };

    // fn(value), once there is one
    template<typename T, typename Fn>
    auto then(ValueTask<T> source, Fn fn) -> ValueTask<decltype(fn(declval<T>()))> {
        using U = decltype(fn(declval<T>()));
        if (source.value.has_value()) {
            return fn(move(*source.value));
        }
        return [](Task<T> task, Fn fn) -> Task<U> {
            co_return fn(co_await task);
        }(move(*source.task), move(fn));
    }

    // ========================================================================
    // Awaitable
    //   Generic bridge between a coroutine and an external async event source
    //   (e.g. io_uring, timers, inter-thread signals).
    //
    //   OnSuspend: void(Waker)
    //     Called when the coroutine suspends. Keep the waker and submit the async operation;
    //     wake() it once the operation completes. Store the operation's result where the
    //     coroutine can read it before waking: the coroutine runs later, from the scheduler.
    //
    //   OnResume: Result()
    //     Called to extract the result after the coroutine is woken.
    //
    //   OnDelete: void() — must be TriviallyCopyable (no reference captures)
    //     Called in ~Awaitable only if the coroutine is destroyed before it was woken. Use to
    //     forget the waker on_suspend handed out. Capture pointers, not references — the
    //     TriviallyCopyable constraint enforces this at compile time.
    // ========================================================================
    template<typename OnSuspend, typename OnResume, typename OnDelete = detail::NoOp>
        requires TriviallyCopyable<OnDelete>
    struct [[nodiscard]] Awaitable {
        OnSuspend          on_suspend;
        OnResume           on_resume;
        OnDelete           on_delete;
        detail::Suspension suspension;

        Awaitable(OnSuspend s, OnResume r)
            : on_suspend(move(s))
            , on_resume(move(r)) {
        }
        Awaitable(OnSuspend s, OnResume r, OnDelete d)
            : on_suspend(move(s))
            , on_resume(move(r))
            , on_delete(move(d)) {
        }
        Awaitable(const Awaitable&)            = delete;
        Awaitable& operator=(const Awaitable&) = delete;

        bool await_ready() noexcept {
            return false;
        }

        void await_suspend(std::coroutine_handle<> h) {
            suspend(suspension, h);
            on_suspend(Waker{&suspension.waiter});
        }

        decltype(auto) await_resume() {
            resumed(suspension);
            return on_resume();
        }

        ~Awaitable() {
            if (suspension.waiter.handle && !suspension.waiter.woken) {
                on_delete();
            }
        }
    };

    template<typename OnSuspend, typename OnResume>
    Awaitable(OnSuspend, OnResume) -> Awaitable<OnSuspend, OnResume, detail::NoOp>;

    template<typename OnSuspend, typename OnResume, typename OnDelete>
    Awaitable(OnSuspend, OnResume, OnDelete) -> Awaitable<OnSuspend, OnResume, OnDelete>;

    // ========================================================================
    // generator
    //   @note lazy
    // ========================================================================
    template<typename T>
    struct [[nodiscard]] Generator {
        // ====================================================================
        // built-in api (e.g. co_await)
        // ====================================================================
        struct promise_type {
            Optional<T> current;

            Generator get_return_object() noexcept {
                return Generator{std::coroutine_handle<promise_type>::from_promise(*this)};
            }

            std::suspend_always initial_suspend() noexcept {
                return {};
            }
            std::suspend_always final_suspend() noexcept {
                return {};
            }

            std::suspend_always yield_value(T value) {
                current.emplace(move(value));
                return {};
            }

            void return_void() noexcept {
            }
            void unhandled_exception() {
            }
        };

        struct Iterator {
            std::coroutine_handle<promise_type> handle;

            Iterator& operator++() {
                assert_true(handle && !handle.done(), "incremented past-end generator iterator");
                handle.resume();
                if (handle.done()) {
                    handle = nullptr;
                }
                return *this;
            }

            T& operator*() const {
                return handle.promise().current.value();
            }
            T* operator->() const {
                return &handle.promise().current.value();
            }

            bool operator==(const Iterator& other) const noexcept {
                return handle == other.handle;
            }
        };

        Iterator begin() {
            if (handle) {
                handle.resume();
            }
            if (!handle || handle.done()) {
                return end();
            }
            return Iterator{handle};
        }

        Iterator end() noexcept {
            return Iterator{nullptr};
        }

        // ====================================================================
        // manual api
        // ====================================================================
        Optional<T> next() {
            if (!handle || handle.done()) {
                return {};
            }
            handle.resume();
            if (handle.done()) {
                return {};
            }
            return Optional<T>{move(handle.promise().current.value())};
        }

        // ====================================================================
        // constructors/destructors
        // ====================================================================
        Generator(Generator&& other) noexcept
            : handle(other.handle) {
            other.handle = nullptr;
        }

        Generator& operator=(Generator&& other) noexcept {
            if (this != &other) {
                destroy();
                handle       = other.handle;
                other.handle = nullptr;
            }
            return *this;
        }

        Generator(const Generator&)            = delete;
        Generator& operator=(const Generator&) = delete;
        ~Generator() {
            destroy();
        }

    private:
        std::coroutine_handle<promise_type> handle;
        explicit Generator(std::coroutine_handle<promise_type> h) noexcept
            : handle(h) {
        }
        void destroy() {
            if (handle) {
                handle.destroy();
                handle = nullptr;
            }
        }
    };
}
