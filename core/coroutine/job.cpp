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

    static void add_job(JobSet& jobs, JobPromise& p) {
        p.set  = &jobs;
        p.next = jobs.head;
        if (jobs.head) {
            jobs.head->prev = &p;
        }
        jobs.head = &p;
        jobs.count++;
        detail::thread_scheduler().unfinished_jobs++;
    }

    static void remove_job(JobPromise& p) {
        JobSet& jobs = *p.set;
        if (p.prev) {
            p.prev->next = p.next;
        } else {
            jobs.head = p.next;
        }
        if (p.next) {
            p.next->prev = p.prev;
        }
        jobs.count--;
        detail::thread_scheduler().unfinished_jobs--;
    }

    // @note the frame is suspended at its end here, so freeing it is safe
    std::coroutine_handle<> JobPromise::FinalAwaiter::await_suspend(JobHandle h) noexcept {
        JobPromise&             p    = h.promise();
        JobSet&                 jobs = *p.set;
        std::coroutine_handle<> next = fiber::finished(nullptr);
#ifdef PLEXDB_EXCEPTIONS
        if (p.exception && !jobs.exception) {
            jobs.exception = p.exception;
        }
#endif
        remove_job(p);
        wake_all(jobs.changed);
        h.destroy();
        return next;
    }

    JobSet::JobSet(JobSet&& other) {
        assert_true(!running(other), "job set moved while running");
#ifdef PLEXDB_EXCEPTIONS
        exception       = other.exception;
        other.exception = nullptr;
#endif
    }

    JobSet& JobSet::operator=(JobSet&& other) {
        if (this != &other) {
            assert_true(!running(*this) && !running(other), "job set moved while running");
#ifdef PLEXDB_EXCEPTIONS
            exception       = other.exception;
            other.exception = nullptr;
#endif
        }
        return *this;
    }

    JobSet::~JobSet() {
        cancel(*this);
    }

    void start(JobSet& jobs, Task<> task) {
        JobPromise& p = job_frame(move(task)).handle.promise();
        add_job(jobs, p);
        detail::schedule(p.start);
    }

    bool running(const JobSet& jobs) {
        return jobs.count > 0;
    }

    void detail::rethrow_failure([[maybe_unused]] JobSet& jobs) {
#ifdef PLEXDB_EXCEPTIONS
        if (jobs.exception) {
            std::exception_ptr exception = jobs.exception;
            jobs.exception               = nullptr;
            std::rethrow_exception(exception);
        }
#endif
    }

    Task<> join(JobSet& jobs) {
        co_await wait(jobs.changed, [&jobs] { return !running(jobs); });
        detail::rethrow_failure(jobs);
    }

    void cancel(JobSet& jobs) {
        while (jobs.head) {
            JobPromise& p = *jobs.head;
            remove_job(p);
            fiber::destroy(JobHandle::from_promise(p));
        }
    }
}
