module;
#include <coroutine>

#include <plexdb/macros/macros.h>

module plexdb.coroutine.sync;

import plexdb.base;
import plexdb.coroutine.base;

namespace plexdb::coroutine {
    // ========================================================================
    // WaitQueue
    // ========================================================================
    WaitQueue::WaitQueue(WaitQueue&& other) {
        assert_true(other.waiters.length == 0, "wait queue moved with coroutines waiting in it");
    }

    WaitQueue& WaitQueue::operator=(WaitQueue&& other) {
        assert_true(waiters.length == 0 && other.waiters.length == 0, "wait queue moved with coroutines waiting in it");
        return *this;
    }

    // @note the waiters stay suspended until their frames are destroyed
    WaitQueue::~WaitQueue() {
        while (unlink_front(waiters)) {
        }
    }

    void detail::WaitAwaiter::await_suspend(std::coroutine_handle<> h) {
        suspend(suspension, h);
        link_back(queue->waiters, suspension.waiter);
    }

    void detail::WaitAwaiter::await_resume() {
        resumed(suspension);
    }

    detail::WaitAwaiter::~WaitAwaiter() {
        if (suspension.waiter.pass_on && !suspension.resumed) {
            wake_one(*queue);
        }
    }

    detail::WaitAwaiter wait(WaitQueue& q) {
        return detail::WaitAwaiter{.queue = &q, .suspension = {}};
    }

    void wake_one(WaitQueue& q) {
        if (detail::Waiter* w = unlink_front(q.waiters)) {
            w->pass_on = true;
            schedule(*w);
        }
    }

    void wake_all(WaitQueue& q) {
        while (detail::Waiter* w = unlink_front(q.waiters)) {
            schedule(*w);
        }
    }

    bool empty(const WaitQueue& q) {
        return q.waiters.length == 0;
    }

    U64 waiter_count(const WaitQueue& q) {
        return q.waiters.length;
    }

    // ========================================================================
    // Event
    // ========================================================================
    void set(Event& e) {
        e.is_set = true;
        wake_all(e.waiters);
    }

    Task<> wait(Event& e) {
        while (!e.is_set) {
            co_await wait(e.waiters);
        }
    }

    // ========================================================================
    // Mutex
    // ========================================================================
    bool detail::LockAwaiter::await_ready() {
        return try_lock(*mutex);
    }

    void detail::LockAwaiter::await_suspend(std::coroutine_handle<> h) {
        suspend(suspension, h);
        link_back(mutex->waiters.waiters, suspension.waiter);
    }

    void detail::LockAwaiter::await_resume() {
        resumed(suspension);
    }

    // @note woken means unlock() handed it the lock
    detail::LockAwaiter::~LockAwaiter() {
        if (suspension.waiter.woken && !suspension.resumed) {
            unlock(*mutex);
        }
    }

    detail::LockAwaiter lock(Mutex& m) {
        return detail::LockAwaiter{.mutex = &m, .suspension = {}};
    }

    bool try_lock(Mutex& m) {
        if (m.held) {
            return false;
        }
        m.held = true;
        return true;
    }

    void unlock(Mutex& m) {
        assert_true(m.held, "unlock of a mutex that is not held");
        if (empty(m.waiters)) {
            m.held = false;
            return;
        }
        wake_one(m.waiters);
    }

    LockGuard::~LockGuard() {
        if (mutex) {
            unlock(*mutex);
        }
    }
}
