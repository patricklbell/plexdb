module;
#include <coroutine>

export module plexdb.event_loop;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.os;

using namespace plexdb;

export namespace plexdb::event_loop {
    using OnEventFunctor    = AutoFunctor<void(const os::PollEvent&)>;
    using BeforeWaitFunctor = AutoFunctor<void()>;
}

export namespace plexdb {
    struct EventWatcher;

    // Waits for the operating system on behalf of a thread's coroutines: once none is ready it
    // sleeps until a watched file or socket has an event, and passes that to its watcher.
    // @note non-movable: its watchers point at it, and must be destroyed first
    struct EventLoop {
        static constexpr U64 MAX_EVENTS_PER_WAIT = 256; // further events stay queued for the next wait

        os::Poll                                    poll;
        DynamicArray<EventWatcher*>                 watchers;
        DynamicTaggedMap<os::Handle, EventWatcher*> watched;
        os::PollEvent                               events[MAX_EVENTS_PER_WAIT];

        EventLoop() = default;
        ~EventLoop();
        EventLoop(const EventLoop&)            = delete;
        EventLoop& operator=(const EventLoop&) = delete;
    };

    // Reacts to the events of what it watches by waking coroutines. Part of its loop until destroyed.
    // @note the callbacks run between coroutines: they may wake them and call watch() and unwatch(),
    // but not create, move or destroy watchers
    struct EventWatcher {
        EventLoop*                    loop = nullptr; // null for one that watches nothing
        event_loop::OnEventFunctor    on_event;
        event_loop::BeforeWaitFunctor before_wait; // the loop is about to sleep: submit what is queued

        EventWatcher() = default;
        explicit EventWatcher(EventLoop& loop, event_loop::OnEventFunctor on_event, event_loop::BeforeWaitFunctor before_wait = {});
        ~EventWatcher();
        EventWatcher(EventWatcher&& other) noexcept;
        EventWatcher& operator=(EventWatcher&& other) noexcept;
        EventWatcher(const EventWatcher&)            = delete;
        EventWatcher& operator=(const EventWatcher&) = delete;
    };
}

namespace plexdb::event_loop {
    // false when nothing is watched, so no event can come
    bool wait_for_events(EventLoop& loop);
}

export namespace plexdb::event_loop {
    inline constexpr os::PollEventMask READABLE = os::PollEventMask::Read | os::PollEventMask::Error | os::PollEventMask::HangUp;

    // @precondition no watcher of the loop watches it already
    void watch(EventWatcher& watcher, os::Handle file_or_socket, os::PollEventMask events = READABLE);
    // @precondition it is still open
    void unwatch(EventWatcher& watcher, os::Handle file_or_socket);

    // Runs `task` as the main task and returns its result. Call it from plain code, never from
    // inside a coroutine; see coroutine::run.
    template<typename T>
    T run(EventLoop& loop, coroutine::Task<T> task) {
        auto block = [&loop] {
            return wait_for_events(loop);
        };
        return coroutine::run(plexdb::move(task), block);
    }

    // Returns once the notifier is signalled, or at once if it was since the last wait.
    // @precondition nobody else waits for this notifier
    coroutine::Task<> wait(EventLoop& loop, os::Notifier& notifier);
}
