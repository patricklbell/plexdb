module;
#include <coroutine>
#include <exception>

#include <plexdb/macros/macros.h>

module plexdb.coroutine;

import plexdb.base;
import plexdb.coroutine.fiber;

namespace plexdb::coroutine {
    using JobPromise = detail::JobFrame::promise_type;
    using JobHandle  = std::coroutine_handle<JobPromise>;

    static detail::JobFrame job_frame(Task<> task) {
        co_await task;
    }

    detail::JobFrame JobPromise::get_return_object() noexcept {
        auto h = JobHandle::from_promise(*this);
        fiber::created(fiber_state, h.address(), true);
        start.handle = h;
        return detail::JobFrame{h};
    }

    void JobPromise::unhandled_exception() noexcept {
#ifdef PLEXDB_EXCEPTIONS
        exception = std::current_exception();
#endif
    }

    static void unlink_from_set(JobPromise& p) {
        JobSet& set = *p.set;
        if (p.set_prev) {
            p.set_prev->set_next = p.set_next;
        } else {
            set.head = p.set_next;
        }
        if (p.set_next) {
            p.set_next->set_prev = p.set_prev;
        }
        set.count--;
        p.set      = nullptr;
        p.set_prev = nullptr;
        p.set_next = nullptr;
    }

    // @note the frame is parked at its end here, so freeing it is safe
    std::coroutine_handle<> JobPromise::FinalAwaiter::await_suspend(JobHandle h) noexcept {
        JobPromise&             p    = h.promise();
        std::coroutine_handle<> next = fiber::finished(nullptr);
        if (p.job) {
            wake_all(p.job->done);
            return next;
        }

        JobSet& set = *p.set;
#ifdef PLEXDB_EXCEPTIONS
        if (p.exception && !set.exception) {
            set.exception = p.exception;
        }
#endif
        unlink_from_set(p);
        wake_all(set.changed);
        h.destroy();
        return next;
    }

    // ========================================================================
    // Job
    // ========================================================================
    static void free_frame(Job& job) {
        if (job.frame) {
            fiber::destroy(job.frame);
            job.frame = nullptr;
        }
    }

    Job::Job(Job&& other) {
        assert_true(!running(other), "job moved while running");
        frame       = other.frame;
        other.frame = nullptr;
        if (frame) {
            frame.promise().job = this;
        }
    }

    Job& Job::operator=(Job&& other) {
        if (this != &other) {
            assert_true(!running(*this) && !running(other), "job moved while running");
            free_frame(*this);
            frame       = other.frame;
            other.frame = nullptr;
            if (frame) {
                frame.promise().job = this;
            }
        }
        return *this;
    }

    Job::~Job() {
        assert_true(!running(*this), "job destroyed while running: join it first");
        free_frame(*this);
    }

    void start(Job& job, Task<> task) {
        assert_true(!running(job), "job started while still running");
        free_frame(job);
        job.frame               = job_frame(move(task)).handle;
        job.frame.promise().job = &job;
        detail::schedule(job.frame.promise().start);
    }

    bool running(const Job& job) {
        return job.frame && !job.frame.done();
    }

    static void finish(Job& job) {
#ifdef PLEXDB_EXCEPTIONS
        std::exception_ptr exception = job.frame ? job.frame.promise().exception : nullptr;
#endif
        free_frame(job);
#ifdef PLEXDB_EXCEPTIONS
        if (exception) {
            std::rethrow_exception(exception);
        }
#endif
    }

    Task<> join(Job& job) {
        while (running(job)) {
            co_await wait(job.done);
        }
        finish(job);
    }

    void dangerously_cancel(Job& job) {
        free_frame(job);
    }

    void detail::finish_root(Job& root) {
        finish(root);
    }

    // ========================================================================
    // JobSet
    // ========================================================================
    JobSet::~JobSet() {
        assert_true(count == 0, "job set destroyed while a task runs: join them first");
    }

    void spawn(JobSet& set, Task<> task) {
        JobHandle   h = job_frame(move(task)).handle;
        JobPromise& p = h.promise();
        p.set         = &set;
        p.set_next    = set.head;
        if (set.head) {
            set.head->set_prev = &p;
        }
        set.head = &p;
        set.count++;
        detail::schedule(p.start);
    }

    Task<> join_all(JobSet& set) {
        while (set.count > 0) {
            co_await wait(set.changed);
        }
#ifdef PLEXDB_EXCEPTIONS
        if (set.exception) {
            std::exception_ptr exception = set.exception;
            set.exception                = nullptr;
            std::rethrow_exception(exception);
        }
#endif
    }

    void dangerously_cancel_all(JobSet& set) {
        while (set.head) {
            JobPromise& p = *set.head;
            unlink_from_set(p);
            fiber::destroy(JobHandle::from_promise(p));
        }
    }
}
