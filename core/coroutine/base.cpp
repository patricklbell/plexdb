module;
#include <coroutine>
#include <exception>

#include <plexdb/macros/macros.h>

module plexdb.coroutine;

import plexdb.base;
import plexdb.coroutine.debug;
import plexdb.coroutine.fiber;

namespace plexdb::coroutine::detail {
    static thread_local Scheduler g_scheduler;

    Waiter::~Waiter() {
        assert_true(list == nullptr || unwinding(), "a coroutine was destroyed while it waits");
        if (list) {
            unlink(*this);
        }
    }

    void link_back(WaiterList& list, Waiter& waiter) {
        assert_true(waiter.list == nullptr, "waiter is already in a list");
        waiter.list = &list;
        waiter.prev = list.tail;
        waiter.next = nullptr;
        if (list.tail) {
            list.tail->next = &waiter;
        } else {
            list.head = &waiter;
        }
        list.tail = &waiter;
        list.length++;
    }

    void unlink(Waiter& waiter) {
        WaiterList& list = *waiter.list;
        if (waiter.prev) {
            waiter.prev->next = waiter.next;
        } else {
            list.head = waiter.next;
        }
        if (waiter.next) {
            waiter.next->prev = waiter.prev;
        } else {
            list.tail = waiter.prev;
        }
        list.length--;
        waiter.list = nullptr;
        waiter.prev = nullptr;
        waiter.next = nullptr;
    }

    Waiter* unlink_front(WaiterList& list) {
        Waiter* front = list.head;
        if (front) {
            unlink(*front);
        }
        return front;
    }

    Scheduler& thread_scheduler() {
        return g_scheduler;
    }

    bool unwinding() noexcept {
#ifdef PLEXDB_EXCEPTIONS
        return std::uncaught_exceptions() > 0;
#else
        return false;
#endif
    }

    RunScope::RunScope()
        : scheduler(&g_scheduler) {
        assert_true(!scheduler->running, "run() is already active on this thread: it must not be nested");
        scheduler->running = true;
    }

    RunScope::~RunScope() {
        Conditional<k_debug, debug::FrameLink, debug::EmptyFrame> none{};
        debug::restore_frame(none);
        scheduler->running = false;
    }

    void schedule(Waiter& waiter) {
        assert_true(waiter.handle && waiter.list == nullptr, "scheduled a waiter that is not suspended or already queued");
        link_back(g_scheduler.ready, waiter);
    }

    bool run_ready(Scheduler& s) {
        bool ran = false;
        while (Waiter* w = unlink_front(s.ready)) {
            ran = true;
            // a resumed coroutine restores its own async stack; a new job starts with none
            Conditional<k_debug, debug::FrameLink, debug::EmptyFrame> none{};
            debug::restore_frame(none);
            w->handle.resume();
        }
        return ran;
    }

    void suspend(Suspension& s, std::coroutine_handle<> h) {
        debug::save_frame(s.saved_frame);
        fiber::park(s.parked);
        s.waiter.handle = h;
    }

    void resumed(Suspension& s) {
        // an awaiter whose await_ready succeeded never suspended
        if (!s.waiter.handle) {
            return;
        }
        debug::restore_frame(s.saved_frame);
        fiber::unpark(s.parked);
    }

    Task<void> TaskPromise<void>::get_return_object() noexcept {
        debug::capture_frame_from_stacktrace(this->debug_frame);
        auto h = std::coroutine_handle<TaskPromise<void>>::from_promise(*this);
        fiber::created(this->fiber_state, h.address(), false);
        return Task<void>{h};
    }
}

namespace plexdb::coroutine {
    bool has_ready() {
        return detail::thread_scheduler().ready.length > 0;
    }

    detail::YieldAwaiter yield() {
        return detail::YieldAwaiter{};
    }
}
