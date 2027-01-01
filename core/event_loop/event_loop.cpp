module;
#include <plexdb/macros/macros.h>
#include <coroutine>
#include <new>
#include <plexdb/support/tracy/tracy.hpp>

module plexdb.event_loop;

namespace plexdb {
    EventLoop::~EventLoop() {
        assert_true(sources.length == 0, "an event loop is destroyed before its sources");
    }

    EventSource::EventSource(EventLoop& in_loop, event_loop::OnEventFunctor on_event, event_loop::BeforeWaitFunctor before_wait)
        : loop(&in_loop)
        , callbacks(new(os::allocate(sizeof(event_loop::Callbacks))) event_loop::Callbacks{move(on_event), move(before_wait)}, sizeof(event_loop::Callbacks)) {
        push_back(loop->sources, callbacks.ptr);
    }

    EventSource::~EventSource() {
        if (loop == nullptr) {
            return;
        }
        // @note backwards, as removing an entry moves the last one into its place
        for (U64 i = loop->watching.entries.length; i > 0; i--) {
            auto entry = loop->watching.entries[i - 1];
            if (entry.second == callbacks.ptr) {
                event_loop::unwatch(*this, entry.first);
            }
        }
        remove_value(loop->sources, callbacks.ptr);
    }

    EventSource::EventSource(EventSource&& other) noexcept
        : loop(exchange(other.loop, nullptr))
        , callbacks(move(other.callbacks)) {
    }

    EventSource& EventSource::operator=(EventSource&& other) noexcept {
        if (this != &other) {
            this->~EventSource();
            new (this) EventSource{move(other)};
        }
        return *this;
    }
}

namespace plexdb::event_loop {
    void watch(EventSource& source, os::Handle handle, os::PollEventMask events) {
        assert_true(source.loop != nullptr, "a source without an event loop cannot watch");
        bool added = try_insert(source.loop->watching, handle, source.callbacks.ptr) != nullptr;
        assert_true(added, "the event loop already watches this handle");
        os::poll_unblock_on(source.loop->poll, handle, events);
    }

    void unwatch(EventSource& source, os::Handle handle) {
        remove(source.loop->watching, handle);
        os::poll_dont_unblock_on(source.loop->poll, handle);
    }

    bool wait_for_events(EventLoop& loop) {
        if (length(loop.watching) == 0) {
            return false;
        }
        for (Callbacks* source : loop.sources) {
            if (source->before_wait) {
                source->before_wait();
            }
        }
        if (coroutine::has_ready()) {
            return true;
        }

        CappedTArrayView<os::PollEvent> events{loop.events, EventLoop::MAX_EVENTS_PER_WAIT, 0};
        {
            ZoneScopedNC("loop::epoll_wait", 0x808080);
            os::block_until_poll_unblocks_wth_events(loop.poll, &events);
        }
        FrameMarkNamed("loop");
        for (U64 i = 0; i < events.cap; i++) {
            // @note not found if an earlier event's callback unwatched the handle
            if (Callbacks** source = find(loop.watching, events[i].handle)) {
                (*source)->on_event(events[i]);
            }
        }
        return true;
    }

    Interrupt::Interrupt(EventLoop& loop, os::Notifier& notifier)
        : source(loop, OnEventFunctor{[this, &notifier](const os::PollEvent&) {
                     os::drain_notifier(notifier);
                     fired = true;
                     coroutine::wake_all(waiters);
                 }}) {
        watch(source, notifier.read);
    }

    coroutine::Task<> wait(Interrupt& interrupt) {
        return coroutine::wait(interrupt.waiters, [&interrupt] { return interrupt.fired; });
    }
}
