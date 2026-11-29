module;
#include <coroutine>
#include <exception>

#include <plexdb/macros/macros.h>
#include <plexdb/support/tracy/tracy.hpp>

export module plexdb.coroutine.base;

import plexdb.base;
import plexdb.coroutine.debug;
import plexdb.coroutine.fiber;
import plexdb.debug;

namespace plexdb::coroutine {
    struct EmptyManualResumeFlag {
        EmptyManualResumeFlag& operator=(bool) noexcept {
            return *this;
        }
        explicit operator bool() const noexcept {
            return false;
        }
    };
}

export namespace plexdb::coroutine {
    // when a Task's body starts, see Task
    enum class Start {
        Lazy,
        Eager
    };

    // ========================================================================
    // Task<T, S>
    //   Return type of a coroutine producing T. Calling the coroutine creates its frame and
    //   returns a Task owning it; destroying the Task destroys the frame, even mid-body.
    //
    //   Start::Lazy (default): the body runs only once the Task is co_awaited or resume()d.
    //   co_await runs it as part of the caller, which stays suspended until the body
    //   finishes and then continues with its result.
    //   Start::Eager: the body runs during the call up to its first suspension, then carries
    //   on independently of its creator.
    //
    //   A Task that is never co_awaited is a root: start it with resume() (Lazy) or let it
    //   run (Eager), keep the Task alive until done(), and do not co_await it once running.
    // ========================================================================
    template<typename T = void, Start S = Start::Lazy>
    struct [[nodiscard]] Task;

    template<typename T, Start S>
    struct [[nodiscard]] Task {
        // ====================================================================
        // built-in api (e.g. co_await)
        // ====================================================================
        struct promise_type {
            Optional<T> result;
            std::coroutine_handle<> continuation{};
#ifdef PLEXDB_EXCEPTIONS
            std::exception_ptr exception;
#endif
            // @note zero bytes in release builds via [[no_unique_address]] + empty type.
            [[no_unique_address]]
            Conditional<k_debug, debug::Frame, debug::EmptyFrame> debug_frame;

            [[no_unique_address]]
            fiber::FrameStateT fiber_state;

            [[no_unique_address]]
            Conditional<k_debug, bool, EmptyManualResumeFlag> _manually_resumed{};

            Task get_return_object() noexcept {
                debug::capture_frame_from_stacktrace(debug_frame);
                auto h = std::coroutine_handle<promise_type>::from_promise(*this);
                fiber::name_frame(fiber_state, h.address());
                if constexpr (S == Start::Eager) {
                    fiber::run_in_own(fiber_state);
                }
                return Task{h};
            }

            auto initial_suspend() noexcept {
                struct Awaiter {
                    promise_type& p;
                    bool          await_ready() const noexcept {
                        return S == Start::Eager;
                    }
                    void await_suspend(std::coroutine_handle<>) const noexcept {
                    }
                    void await_resume() const noexcept {
                        fiber::enter(fiber::runs_in(p.fiber_state));
                    }
                };
                return Awaiter{*this};
            }

            auto final_suspend() noexcept {
                struct Awaiter {
                    bool await_ready() noexcept {
                        return false;
                    }
                    std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> h) noexcept {
                        debug::pop_frame(h.promise().debug_frame);

                        if (h.promise().continuation) {
                            fiber::suspend_by_transfer();
                            return h.promise().continuation;
                        }
                        fiber::suspend_to_resumer();
                        return std::noop_coroutine();
                    }
                    void await_resume() noexcept {
                    }
                };
                return Awaiter{};
            }

            void return_value(T value) {
                result.emplace(move(value));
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
        };

        bool await_ready() const noexcept {
            return handle.done();
        }

        std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept {
            if constexpr (k_debug) {
                assert_true(!handle.promise()._manually_resumed, "Task::await_suspend: task was already manually resumed (double-resume)");
            }

            debug::push_frame(handle.promise().debug_frame);

            fiber::awaited_from_current(handle.promise().fiber_state, S == Start::Lazy);

            handle.promise().continuation = caller;
            fiber::suspend_by_transfer();
            return handle;
        }

        T await_resume() {
            fiber::enter_if_transferred(fiber::return_to(handle.promise().fiber_state));
#ifdef PLEXDB_EXCEPTIONS
            if (handle.promise().exception) {
                std::rethrow_exception(handle.promise().exception);
            }
#endif
            return move(handle.promise().result.value());
        }

        // ====================================================================
        // manual api
        // ====================================================================
        void resume() {
            if constexpr (k_debug) {
                handle.promise()._manually_resumed = true;
            }
            fiber::run_in_own(handle.promise().fiber_state);
            // @todo manual resume() is an async-stack root: await_suspend/
            // final_suspend push/pop debug_frame in matched pairs for
            // co_await chains, but nothing pairs with a direct .resume() call
            Conditional<k_debug, debug::FrameLink, debug::EmptyFrame> _saved_frame{};
            debug::save_frame(_saved_frame);
            if constexpr (k_debug) {
                debug::g_async_frame = nullptr;
            }
            handle.resume();
            debug::restore_frame(_saved_frame);
        }
        bool done() const {
            return handle.done();
        }
        bool has_value() const {
            return handle.promise().result.has_value();
        }
        T& value() & {
#ifdef PLEXDB_EXCEPTIONS
            if (handle.promise().exception) {
                std::rethrow_exception(handle.promise().exception);
            }
#endif
            assert_true(has_value(), "coroutine result is not ready");
            return handle.promise().result.value();
        }
        const T& value() const& {
#ifdef PLEXDB_EXCEPTIONS
            if (handle.promise().exception) {
                std::rethrow_exception(handle.promise().exception);
            }
#endif
            assert_true(has_value(), "coroutine result is not ready");
            return handle.promise().result.value();
        }

        // ====================================================================
        // constructors/destructors
        // ====================================================================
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
        std::coroutine_handle<promise_type> handle;
        explicit Task(std::coroutine_handle<promise_type> h) noexcept
            : handle(h) {
        }
        void destroy() {
            if (handle) {
                fiber::destroy_frame(handle);
                handle = nullptr;
            }
        }
    };

    template<Start S>
    struct [[nodiscard]] Task<void, S> {
        // ====================================================================
        // built-in api (e.g. co_await)
        // ====================================================================
        struct promise_type {
            std::coroutine_handle<> continuation{};
#ifdef PLEXDB_EXCEPTIONS
            std::exception_ptr exception;
#endif
            [[no_unique_address]]
            Conditional<k_debug, debug::Frame, debug::EmptyFrame> debug_frame;

            [[no_unique_address]]
            fiber::FrameStateT fiber_state;

            [[no_unique_address]]
            Conditional<k_debug, bool, EmptyManualResumeFlag> _manually_resumed{};

            Task get_return_object() noexcept {
                debug::capture_frame_from_stacktrace(debug_frame);
                auto h = std::coroutine_handle<promise_type>::from_promise(*this);
                fiber::name_frame(fiber_state, h.address());
                if constexpr (S == Start::Eager) {
                    fiber::run_in_own(fiber_state);
                }
                return Task{h};
            }

            auto initial_suspend() noexcept {
                struct Awaiter {
                    promise_type& p;
                    bool          await_ready() const noexcept {
                        return S == Start::Eager;
                    }
                    void await_suspend(std::coroutine_handle<>) const noexcept {
                    }
                    void await_resume() const noexcept {
                        fiber::enter(fiber::runs_in(p.fiber_state));
                    }
                };
                return Awaiter{*this};
            }

            auto final_suspend() noexcept {
                struct Awaiter {
                    // @note coroutine pauses after final_suspend, meaning ~Task needs to call destroy
                    bool await_ready() noexcept {
                        return false;
                    }
                    std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> h) noexcept {
                        debug::pop_frame(h.promise().debug_frame);

                        if (h.promise().continuation) {
                            fiber::suspend_by_transfer();
                            return h.promise().continuation;
                        }
                        fiber::suspend_to_resumer();
                        return std::noop_coroutine();
                    }
                    void await_resume() noexcept {
                    }
                };
                return Awaiter{};
            }

            void return_void() noexcept {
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
        };

        bool await_ready() const noexcept {
            return handle.done();
        }

        std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept {
            if constexpr (k_debug) {
                assert_true(!handle.promise()._manually_resumed, "Task::await_suspend: task was already manually resumed (double-resume)");
            }

            debug::push_frame(handle.promise().debug_frame);

            fiber::awaited_from_current(handle.promise().fiber_state, S == Start::Lazy);

            handle.promise().continuation = caller;
            fiber::suspend_by_transfer();
            return handle;
        }

        void await_resume() {
            fiber::enter_if_transferred(fiber::return_to(handle.promise().fiber_state));
#ifdef PLEXDB_EXCEPTIONS
            if (handle.promise().exception) {
                std::rethrow_exception(handle.promise().exception);
            }
#endif
        }

        // ====================================================================
        // manual api
        // ====================================================================
        void resume() {
            if constexpr (k_debug) {
                handle.promise()._manually_resumed = true;
            }
            fiber::run_in_own(handle.promise().fiber_state);

            Conditional<k_debug, debug::FrameLink, debug::EmptyFrame> _saved_frame{};
            debug::save_frame(_saved_frame);
            if constexpr (k_debug) {
                debug::g_async_frame = nullptr;
            }
            handle.resume();
            debug::restore_frame(_saved_frame);
        }
        bool done() const {
            return handle.done();
        }

        // ====================================================================
        // constructors/destructors
        // ====================================================================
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
        std::coroutine_handle<promise_type> handle;
        explicit Task(std::coroutine_handle<promise_type> h) noexcept
            : handle(h) {
        }
        void destroy() {
            if (handle) {
                fiber::destroy_frame(handle);
                handle = nullptr;
            }
        }
    };

    // ========================================================================
    //   Generic bridge between a coroutine and an external async event source
    //   (e.g. io_uring, timers, inter-thread signals).
    //
    //   OnSuspend: void(std::coroutine_handle<>)
    //     Called when the coroutine suspends. Register the handle and submit
    //     the async operation.
    //
    //   OnResume: Result()
    //     Called to extract the result after the coroutine is woken.
    //
    //   OnDelete: void() — must be TriviallyCopyable (no reference captures)
    //     Called in ~Awaitable only if the coroutine was destroyed while
    //     suspended (i.e. await_resume was never called). Use to undo
    //     whatever on_suspend registered. Capture pointers, not references —
    //     the TriviallyCopyable constraint enforces this at compile time.
    // ========================================================================
    struct NoOp {
        void operator()() const noexcept {
        }
    };

    template<typename OnSuspend, typename OnResume, typename OnDelete = NoOp>
        requires TriviallyCopyable<OnDelete>
    struct [[nodiscard]] Awaitable {
        OnSuspend on_suspend;
        OnResume  on_resume;
        OnDelete  on_delete;
        bool      _resumed = false;

        Awaitable(OnSuspend s, OnResume r)
            : on_suspend(move(s))
            , on_resume(move(r)) {
        }
        Awaitable(OnSuspend s, OnResume r, OnDelete d)
            : on_suspend(move(s))
            , on_resume(move(r))
            , on_delete(move(d)) {
        }

        bool await_ready() noexcept {
            return false;
        }

        void await_suspend(std::coroutine_handle<> h) noexcept {
            debug::save_frame(_saved_frame);

            fiber::save_current(_saved_fiber);
            fiber::suspend_to_resumer();

            on_suspend(h);
        }

        decltype(auto) await_resume() noexcept {
            _resumed = true;

            debug::restore_frame(_saved_frame);

            fiber::enter(fiber::saved(_saved_fiber));

            return on_resume();
        }

        ~Awaitable() {
            if (!_resumed) {
                on_delete();
            }
        }

        [[no_unique_address]]
        Conditional<k_debug, debug::FrameLink, debug::EmptyFrame> _saved_frame{};

        [[no_unique_address]]
        fiber::SavedT _saved_fiber{};
    };

    template<typename OnSuspend, typename OnResume>
    Awaitable(OnSuspend, OnResume) -> Awaitable<OnSuspend, OnResume, NoOp>;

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

            bool operator!=(const Iterator& other) const noexcept {
                return handle != other.handle;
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
