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

namespace plexdb::event_loop {
    struct Callbacks {
        OnEventFunctor    on_event;
        BeforeWaitFunctor before_wait;
    };
}

export namespace plexdb {
    // Waits for the operating system on behalf of a thread's coroutines: once none is ready it
    // sleeps until a watched handle has an event, and passes the event to the source watching it.
    // @note non-movable: its sources point at it, and must be destroyed first
    struct EventLoop {
        static constexpr U64 MAX_EVENTS_PER_WAIT = 256; // further events stay queued for the next wait

        os::Poll                                             poll;
        DynamicArray<event_loop::Callbacks*>                 sources;
        DynamicTaggedMap<os::Handle, event_loop::Callbacks*> watching;
        os::PollEvent                                        events[MAX_EVENTS_PER_WAIT];

        EventLoop() = default;
        ~EventLoop();
        EventLoop(const EventLoop&)            = delete;
        EventLoop& operator=(const EventLoop&) = delete;
    };

    // Turns the events of the handles it watches into wakes. Part of its loop until destroyed.
    // @note the callbacks run between coroutines: they may wake them and watch handles, but neither
    // create nor destroy sources
    struct EventSource {
        EventLoop*                       loop = nullptr; // null for an empty source, which does nothing
        UniquePtr<event_loop::Callbacks> callbacks;

        EventSource() = default;
        // `before_wait` runs each time the loop is about to sleep, to submit what coroutines queued
        explicit EventSource(EventLoop& loop, event_loop::OnEventFunctor on_event, event_loop::BeforeWaitFunctor before_wait = {});
        ~EventSource();
        EventSource(EventSource&& other) noexcept;
        EventSource& operator=(EventSource&& other) noexcept;
        EventSource(const EventSource&)            = delete;
        EventSource& operator=(const EventSource&) = delete;
    };
}

namespace plexdb::event_loop {
    // false when nothing is watched, so no event can come
    bool wait_for_events(EventLoop& loop);
}

export namespace plexdb::event_loop {
    inline constexpr os::PollEventMask READABLE = os::PollEventMask::Read | os::PollEventMask::Error | os::PollEventMask::HangUp;

    // @precondition no source of the loop watches the handle
    void watch(EventSource& source, os::Handle handle, os::PollEventMask events = READABLE);
    // @precondition the handle is still open
    void unwatch(EventSource& source, os::Handle handle);

    // Runs `task` as the main task and returns its result. Call it from plain code, never from
    // inside a coroutine; see coroutine::run.
    template<typename T>
    T run(EventLoop& loop, coroutine::Task<T> task) {
        auto block = [&loop] {
            return wait_for_events(loop);
        };
        return coroutine::run(plexdb::move(task), block);
    }

    // Fires once, when the notifier is signalled: from another thread or a signal handler.
    // @note non-movable: its source points at it. The notifier must outlive it
    struct Interrupt {
        bool                 fired = false;
        coroutine::WaitQueue waiters;
        EventSource          source;

        Interrupt(EventLoop& loop, os::Notifier& notifier);
        Interrupt(const Interrupt&)            = delete;
        Interrupt& operator=(const Interrupt&) = delete;
    };

    coroutine::Task<> wait(Interrupt& interrupt);
}
