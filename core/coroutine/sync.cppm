module;
#include <coroutine>

#include <plexdb/macros/macros.h>

export module plexdb.coroutine:sync;

import plexdb.base;
import :base;

export namespace plexdb::coroutine {
    struct WaitQueue;
    struct Mutex;
    struct LockGuard;
}

namespace plexdb::coroutine::detail {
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

        bool      await_ready();
        void      await_suspend(std::coroutine_handle<> h);
        LockGuard await_resume();
        ~LockAwaiter();
    };
}

export namespace plexdb::coroutine {
    // ========================================================================
    // WaitQueue
    //   Coroutines suspended until someone wakes them, FIFO: another coroutine, or an event
    //   source (io_uring, a timer) that keeps a queue for each operation in flight.
    //
    //   A woken coroutine runs later, after others may have run, so a condition is checked
    //   again: co_await wait(q, [&] { return done; }). Nothing else runs between the check and
    //   the wait, so no wake is lost.
    //
    //   A waiter destroyed after wake_one() but before running passes its wake on to the next
    //   @note so wake with wake_all() when the queue may be reused for something else meanwhile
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

}

namespace plexdb::coroutine::detail {
    template<typename Condition>
    Task<> wait_until(WaitQueue& q, Condition condition) {
        while (!condition()) {
            co_await wait(q);
        }
    }
}

export namespace plexdb::coroutine {
    // waits until condition() holds, checked now and after every wake
    template<typename Condition>
    Task<> wait(WaitQueue& q, Condition condition) {
        if (condition()) {
            return finished_task();
        }
        return detail::wait_until(q, move(condition));
    }

    // ========================================================================
    // Mutex
    //   FIFO lock, held until the guard is destroyed, also when its coroutine is:
    //     LockGuard guard = co_await lock(m);
    //
    //   unlock() passes ownership to the oldest waiter, so `held` stays true and no coroutine
    //   arriving meanwhile can take it first. A waiter destroyed after that passes it on.
    // ========================================================================
    struct Mutex {
        bool      held = false;
        WaitQueue waiters;
    };

    detail::LockAwaiter lock(Mutex& m);
    bool                try_lock(Mutex& m);
    void                unlock(Mutex& m);
    // the mutex stays locked until unlock(), for a lock that outlives the scope taking it
    void leave_locked(LockGuard&& guard);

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
