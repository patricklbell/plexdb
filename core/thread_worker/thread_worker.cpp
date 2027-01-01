module;
#include <plexdb/macros/macros.h>

module plexdb.thread_worker;

namespace plexdb::thread_worker {
    struct Lock {
        os::Handle mutex;

        explicit Lock(os::Handle in)
            : mutex(in) {
            os::mutex_lock(mutex);
        }
        ~Lock() {
            os::mutex_unlock(mutex);
        }
        Lock(const Lock&)            = delete;
        Lock& operator=(const Lock&) = delete;
    };

    // null once the worker stops
    static Work* next_work(ThreadWorker& worker) {
        worker.available.wait();
        Lock lock{worker.mutex};
        if (worker.stopping) {
            return nullptr;
        }
        Work* work = worker.queued[0];
        remove_value(worker.queued, work);
        return work;
    }

    static void run_queued(ThreadWorker& worker) {
        while (Work* work = next_work(worker)) {
            work->run(work);
            {
                Lock lock{worker.mutex};
                push_back(worker.finished, work);
            }
            os::signal_notify_safe(worker.finished_some);
        }
    }

    static void complete_finished(ThreadWorker& worker) {
        DynamicArray<Work*> finished;
        {
            Lock lock{worker.mutex};
            finished        = move(worker.finished);
            worker.finished = {};
        }
        for (Work* work : finished) {
            work->returned = true;
            coroutine::wake_all(work->finished);
        }
    }

    // finishes what the thread is running and wakes those whose work is still queued, to fail
    static void stop(ThreadWorker& worker) {
        {
            Lock lock{worker.mutex};
            worker.stopping = true;
        }
        worker.available.signal();
        worker.thread = {};
        for (Work* work : worker.queued) {
            coroutine::wake_all(work->finished);
        }
    }

    Submitted::Submitted(ThreadWorker& in_worker, Work* in_work)
        : worker(in_worker)
        , work(in_work) {
        {
            Lock lock{worker.mutex};
            assert_true_always(!worker.stopping, "work given to a worker that has stopped");
            push_back(worker.queued, work);
        }
        if (worker.submitted++ == 0) {
            event_loop::watch(worker.watcher, worker.finished_some.read);
        }
        worker.available.signal();
    }

    Submitted::~Submitted() {
        if (--worker.submitted == 0) {
            event_loop::unwatch(worker.watcher, worker.finished_some.read);
        }
        if (work->returned) {
            return;
        }
        stop(worker);
        remove_value(worker.queued, work);
        remove_value(worker.finished, work);
    }
}

namespace plexdb {
    ThreadWorker::ThreadWorker(EventLoop& loop)
        : mutex(os::mutex_open())
        , watcher(loop, event_loop::OnEventFunctor{[this](const os::PollEvent&) {
                      os::drain_notifier(finished_some);
                      thread_worker::complete_finished(*this);
                  }}) {
        thread = threads::launch("worker", [this]() { thread_worker::run_queued(*this); });
    }

    ThreadWorker::~ThreadWorker() {
        thread_worker::stop(*this);
        assert_true(queued.length == 0 && finished.length == 0, "a coroutine waits for a worker that is destroyed");
        os::mutex_close(mutex);
    }
}
