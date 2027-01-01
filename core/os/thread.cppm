export module plexdb.os.thread;

import plexdb.base;
import plexdb.os.core;
import plexdb.os.signal;

export namespace plexdb::os {
    using ThreadFunction = void (*)(void*);

    Handle thread_launch(ThreadFunction fn, void* arg);
    void   thread_join(Handle handle);
    void   thread_detach(Handle handle);
    void   thread_set_name(Handle handle, const char* name);
    void   thread_set_affinity(Handle handle, U32 core_id);
    void   thread_send_signal(Handle handle, Signal signal);
    Handle thread_current();

    Handle semaphore_open(U32 initial_count);
    void   semaphore_close(Handle handle);
    void   semaphore_signal(Handle handle);
    void   semaphore_wait(Handle handle);

    Handle mutex_open();
    void   mutex_close(Handle handle);
    void   mutex_lock(Handle handle);
    void   mutex_unlock(Handle handle);

    void sleep_ms(U32 ms);
}
