module;
#include <coroutine>

#include <plexdb/macros/macros.h>

export module plexdb.coroutine.sync;

import plexdb.base;
import plexdb.coroutine.base;

export namespace plexdb::coroutine {
    struct WaitQueue;
    struct Mutex;
}

export namespace plexdb::coroutine::detail {
    struct [[nodiscard]] WaitAwaiter {
        WaitQueue* queue;
        Suspension suspension;

        bool await_ready() const noexcept {
            return false;
        }
        void await_suspend(std::coroutine_handle<> h);
        void await_resume();
        ~WaitAwaiter();
    };

    struct [[nodiscard]] LockAwaiter {
        Mutex*     mutex;
        Suspension suspension;

        bool await_ready();
        void await_suspend(std::coroutine_handle<> h);
        void await_resume();
        ~LockAwaiter();
    };
}

export namespace plexdb::coroutine {
    // ========================================================================
    // WaitQueue
    //   Coroutines parked until someone wakes them, FIFO. Like a condition variable without
    //   the lock: nothing else runs between checking a condition and co_await wait(q), so no
    //   wake is lost. A woken coroutine runs later, after other coroutines may have run, so
    //   wait in a loop:
    //     while (!ready) co_await wait(q);
    //
    //   A waiter destroyed after being woken but before running passes its wake on to the
    //   next waiter, so wake_one() is never lost to a cancelled coroutine.
    //   @note movable only while empty: waiters point back at it
    // ========================================================================
    struct WaitQueue {
        detail::WaiterList waiters;

        WaitQueue() = default;
        WaitQueue(WaitQueue&& other);
        WaitQueue& operator=(WaitQueue&& other);
        WaitQueue(const WaitQueue&)            = delete;
        WaitQueue& operator=(const WaitQueue&) = delete;
        ~WaitQueue();
    };

    detail::WaitAwaiter wait(WaitQueue& q);
    void                wake_one(WaitQueue& q);
    void                wake_all(WaitQueue& q);
    bool                empty(const WaitQueue& q);
    U64                 waiter_count(const WaitQueue& q);

    // ========================================================================
    // Event
    //   Set once, waited on by any number of coroutines.
    // ========================================================================
    struct Event {
        bool      is_set = false;
        WaitQueue waiters;
    };

    void   set(Event& e);
    Task<> wait(Event& e);

    // ========================================================================
    // Mutex
    //   FIFO lock with direct handoff: unlock() passes ownership to the oldest waiter, so
    //   `held` stays true and no coroutine arriving meanwhile can take it first. A woken
    //   waiter therefore owns the lock without re-checking.
    //
    //   co_await lock(m) ... unlock(m), or a LockGuard to unlock even if the coroutine is
    //   destroyed while holding it:
    //     co_await lock(m);
    //     LockGuard guard{&m};
    //   A waiter destroyed after being handed the lock passes it on.
    // ========================================================================
    struct Mutex {
        bool      held = false;
        WaitQueue waiters;
    };

    detail::LockAwaiter lock(Mutex& m);
    bool                try_lock(Mutex& m);
    void                unlock(Mutex& m);

    struct [[nodiscard]] LockGuard {
        Mutex* mutex = nullptr;

        explicit LockGuard(Mutex* m)
            : mutex(m) {
        }
        LockGuard(LockGuard&& other) noexcept
            : mutex(other.mutex) {
            other.mutex = nullptr;
        }
        LockGuard(const LockGuard&)            = delete;
        LockGuard& operator=(const LockGuard&) = delete;
        LockGuard& operator=(LockGuard&&)      = delete;
        ~LockGuard();
    };
}
