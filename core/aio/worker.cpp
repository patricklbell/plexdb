module;
#include <plexdb/macros/macros.h>

module plexdb.aio.worker;

namespace plexdb::aio {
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
    static detail::Work* next_work(Worker& worker) {
        worker.available.wait();
        Lock lock{worker.mutex};
        if (worker.stopping) {
            return nullptr;
        }
        detail::Work* work = worker.queued[0];
        remove_value(worker.queued, work);
        return work;
    }

    static void run_queued(Worker& worker) {
        while (detail::Work* work = next_work(worker)) {
            work->run(work);
            {
                Lock lock{worker.mutex};
                push_back(worker.finished, work);
            }
            os::signal_notify_safe(worker.finished_some);
        }
    }

    static void complete(detail::Work* work) {
        work->done = true;
        if (work->unused) {
            work->destroy(work);
        } else {
            coroutine::wake_all(work->waiter);
        }
    }

    static void complete_finished(Worker& worker) {
        DynamicArray<detail::Work*> finished;
        {
            Lock lock{worker.mutex};
            finished        = move(worker.finished);
            worker.finished = {};
        }
        for (detail::Work* work : finished) {
            complete(work);
        }
    }

    void detail::submit(Worker& worker, Work* work) {
        {
            Lock lock{worker.mutex};
            push_back(worker.queued, work);
        }
        worker.available.signal();
    }

    Worker::Worker(os::Poll& poll)
        : mutex(os::mutex_open()) {
        os::poll_unblock_on(poll, finished_some);
        consumer = EventConsumer{
            .max_events = 1,
            .on_unblock = OnUnblockFunctor{[this](const TArrayView<os::PollEvent>& events) {
                if (has_event_for(events, finished_some.read)) {
                    os::drain_notifier(finished_some);
                    complete_finished(*this);
                }
            }}
        };
        thread = threads::launch("worker", [this]() { run_queued(*this); });
    }

    Worker::~Worker() {
        {
            Lock lock{mutex};
            stopping = true;
        }
        available.signal();
        thread = {};
        for (detail::Work* work : queued) {
            push_back(finished, work);
        }
        for (detail::Work* work : finished) {
            assert_true(work->unused, "a coroutine waits for a worker that is destroyed");
            work->destroy(work);
        }
        os::mutex_close(mutex);
    }
}
