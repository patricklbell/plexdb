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

    static void leave_set(JobPromise& p) {
        JobSet& jobs = *p.set;
        if (p.newer) {
            p.newer->older = p.older;
        } else {
            jobs.newest = p.older;
        }
        if (p.older) {
            p.older->newer = p.newer;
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
        leave_set(p);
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
        assert_true_always(!running(*this) || detail::unwinding(), "job set destroyed with jobs running: join them first");
        while (JobPromise* p = newest) {
            leave_set(*p);
            JobHandle::from_promise(*p).destroy();
        }
    }

    void start(JobSet& jobs, Task<> task) {
        JobPromise& p = job_frame(move(task)).handle.promise();
        p.set         = &jobs;
        p.older       = jobs.newest;
        if (p.older) {
            p.older->newer = &p;
        }
        jobs.newest = &p;
        jobs.count++;
        detail::thread_scheduler().unfinished_jobs++;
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
}
