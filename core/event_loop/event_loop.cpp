module;
#include <plexdb/macros/macros.h>
#include <coroutine>
#include <new>
#include <plexdb/support/tracy/tracy.hpp>

module plexdb.event_loop;

namespace plexdb {
    EventLoop::~EventLoop() {
        assert_true(watchers.length == 0, "an event loop is destroyed before its watchers");
    }

    EventWatcher::EventWatcher(EventLoop& in_loop, event_loop::OnEventFunctor in_on_event, event_loop::BeforeWaitFunctor in_before_wait)
        : loop(&in_loop)
        , on_event(move(in_on_event))
        , before_wait(move(in_before_wait)) {
        push_back(loop->watchers, this);
    }

    EventWatcher::~EventWatcher() {
        if (loop == nullptr) {
            return;
        }
        // @note backwards, as removing an entry moves the last one into its place
        for (U64 i = loop->watched.entries.length; i > 0; i--) {
            auto entry = loop->watched.entries[i - 1];
            if (entry.second == this) {
                event_loop::unwatch(*this, entry.first);
            }
        }
        remove_value(loop->watchers, this);
    }

    EventWatcher::EventWatcher(EventWatcher&& other) noexcept
        : loop(exchange(other.loop, nullptr))
        , on_event(move(other.on_event))
        , before_wait(move(other.before_wait)) {
        if (loop == nullptr) {
            return;
        }
        for (EventWatcher*& watcher : loop->watchers) {
            watcher = watcher == &other ? this : watcher;
        }
        for (auto& entry : loop->watched.entries) {
            entry.second = entry.second == &other ? this : entry.second;
        }
    }

    EventWatcher& EventWatcher::operator=(EventWatcher&& other) noexcept {
        if (this != &other) {
            this->~EventWatcher();
            new (this) EventWatcher{move(other)};
        }
        return *this;
    }
}

namespace plexdb::event_loop {
    void watch(EventWatcher& watcher, os::Handle file_or_socket, os::PollEventMask events) {
        assert_true(watcher.loop != nullptr, "a watcher without an event loop cannot watch");
        bool added = try_insert(watcher.loop->watched, file_or_socket, &watcher) != nullptr;
        assert_true(added, "the event loop already watches this");
        os::poll_unblock_on(watcher.loop->poll, file_or_socket, events);
    }

    void unwatch(EventWatcher& watcher, os::Handle file_or_socket) {
        remove(watcher.loop->watched, file_or_socket);
        os::poll_dont_unblock_on(watcher.loop->poll, file_or_socket);
    }

    bool wait_for_events(EventLoop& loop) {
        if (length(loop.watched) == 0) {
            return false;
        }
        for (EventWatcher* watcher : loop.watchers) {
            if (watcher->before_wait) {
                watcher->before_wait();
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
            // @note not found if an earlier event's callback unwatched it
            if (EventWatcher** watcher = find(loop.watched, events[i].file_or_socket)) {
                (*watcher)->on_event(events[i]);
            }
        }
        return true;
    }

    coroutine::Task<> wait(EventLoop& loop, os::Notifier& notifier) {
        coroutine::WaitQueue waiter;
        EventWatcher         watcher{loop, OnEventFunctor{[&](const os::PollEvent&) {
                                 os::drain_notifier(notifier);
                                 coroutine::wake_all(waiter);
                             }}};
        watch(watcher, notifier.read);
        co_await coroutine::wait(waiter);
    }
}
