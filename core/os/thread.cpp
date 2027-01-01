module;
#include <new>
#include <plexdb/macros/macros.h>
#if PLEXDB_OS_LINUX
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <sched.h>
#include <time.h>
#endif

module plexdb.os.thread;

#if CORE_ENABLE_SHIMS
import plexdb.os.shims;
#endif

namespace plexdb::os {

#if PLEXDB_OS_LINUX
    // ========================================================================
    // thread
    // ========================================================================
    struct ThreadStart {
        ThreadFunction fn;
        void*          arg;
    };

    static void* thread_entry(void* raw) {
        ThreadStart start = *static_cast<ThreadStart*>(raw);
        deallocate(raw, sizeof(ThreadStart));
        start.fn(start.arg);
        return nullptr;
    }

    static_assert(sizeof(pthread_t) == sizeof(U64));
    static pthread_t handle_to_pthread(Handle handle) {
        return static_cast<pthread_t>(handle.u64[0]);
    }

    Handle thread_launch(ThreadFunction fn, void* arg) {
        auto*     start = new (allocate(sizeof(ThreadStart))) ThreadStart{.fn = fn, .arg = arg};
        pthread_t thread;
        assert_true_always(pthread_create(&thread, nullptr, thread_entry, start) == 0, "failed to start a thread");
        return Handle{.u64 = {static_cast<U64>(thread)}};
    }

    void thread_join(Handle handle) {
        pthread_join(handle_to_pthread(handle), nullptr);
    }

    void thread_detach(Handle handle) {
        pthread_detach(handle_to_pthread(handle));
    }

    void thread_set_name(Handle handle, const char* name) {
        pthread_setname_np(handle_to_pthread(handle), name);
    }

    void thread_set_affinity(Handle handle, U32 core_id) {
        cpu_set_t cpuset;
        CPU_ZERO(&cpuset);
        CPU_SET(core_id, &cpuset);
        pthread_setaffinity_np(handle_to_pthread(handle), sizeof(cpu_set_t), &cpuset);
    }

    Handle thread_current() {
        // @note returns a handle that should not be joined/freed
        Handle h;
        h.u64[0] = reinterpret_cast<U64>(nullptr);
        return h;
    }

    // ========================================================================
    // semaphore - linux
    // ========================================================================
    Handle semaphore_open(U32 initial_count) {
        auto* sem = reinterpret_cast<sem_t*>(allocate(sizeof(sem_t)));
        sem_init(sem, 0, initial_count);
        Handle h;
        h.u64[0] = reinterpret_cast<U64>(sem);
        return h;
    }

    void semaphore_close(Handle handle) {
        auto* sem = reinterpret_cast<sem_t*>(handle.u64[0]);
        sem_destroy(sem);
        deallocate(sem, sizeof(*sem));
    }

    void semaphore_signal(Handle handle) {
        auto* sem = reinterpret_cast<sem_t*>(handle.u64[0]);
        sem_post(sem);
    }

    void semaphore_wait(Handle handle) {
        auto* sem = reinterpret_cast<sem_t*>(handle.u64[0]);
        // @note a handled signal ends the wait early
        while (sem_wait(sem) != 0 && errno == EINTR) {
        }
    }

    // ========================================================================
    // mutex - linux
    // ========================================================================
    Handle mutex_open() {
        auto* m = reinterpret_cast<pthread_mutex_t*>(allocate(sizeof(pthread_mutex_t)));
        pthread_mutex_init(m, nullptr);
        Handle h;
        h.u64[0] = reinterpret_cast<U64>(m);
        return h;
    }

    void mutex_close(Handle handle) {
        auto* m = reinterpret_cast<pthread_mutex_t*>(handle.u64[0]);
        pthread_mutex_destroy(m);
        deallocate(m, sizeof(*m));
    }

    void mutex_lock(Handle handle) {
        pthread_mutex_lock(reinterpret_cast<pthread_mutex_t*>(handle.u64[0]));
    }

    void mutex_unlock(Handle handle) {
        pthread_mutex_unlock(reinterpret_cast<pthread_mutex_t*>(handle.u64[0]));
    }

    // ========================================================================
    // sleep - linux
    // ========================================================================
    void sleep_ms(U32 ms) {
#if CORE_ENABLE_SHIMS
        if (Shims* shims = current_shims()) {
            shims->sleep_ms(ms);
            return;
        }
#endif
        struct timespec ts;
        ts.tv_sec  = ms / 1000;
        ts.tv_nsec = (ms % 1000) * 1000000L;
        nanosleep(&ts, nullptr);
    }
#endif
}
