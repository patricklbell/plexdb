#include <coroutine>

#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.event_loop;
import plexdb.os;
import plexdb.threads;
import plexdb.test.throwing_asserts;

using namespace plexdb;

namespace {
    // counts the signals of a notifier and wakes those waiting for one
    struct Signal {
        os::Notifier         notifier;
        U64                  count = 0;
        coroutine::WaitQueue waiters;
        EventWatcher         watcher;

        explicit Signal(EventLoop& loop)
            : watcher(loop, event_loop::OnEventFunctor{[this](const os::PollEvent&) {
                          os::drain_notifier(notifier);
                          count++;
                          coroutine::wake_all(waiters);
                      }}) {
            event_loop::watch(watcher, notifier.read);
        }
        Signal(const Signal&)            = delete;
        Signal& operator=(const Signal&) = delete;
    };

    coroutine::Task<> wait(Signal& signal) {
        co_await coroutine::wait(signal.waiters, [&signal] { return signal.count > 0; });
    }
}

TEST_CASE("waiting for a notifier ends when another thread signals it", "[plexdb.event_loop]") {
    EventLoop       loop;
    os::Notifier    notifier;
    threads::Thread thread = threads::launch("signals", [&notifier] { os::signal_notify_safe(notifier); });
    event_loop::run(loop, event_loop::wait(loop, notifier));
    thread = {};
    // signalled before the wait
    os::signal_notify_safe(notifier);
    event_loop::run(loop, event_loop::wait(loop, notifier));
}

TEST_CASE("a watcher gets only the events of what it watches", "[plexdb.event_loop]") {
    EventLoop loop;
    Signal    signalled{loop};
    Signal    quiet{loop};
    os::signal_notify_safe(signalled.notifier);
    event_loop::run(loop, wait(signalled));
    CHECK(signalled.count == 1);
    CHECK(quiet.count == 0);
}

TEST_CASE("more events than one wait returns all arrive", "[plexdb.event_loop]") {
    constexpr U64        COUNT = EventLoop::MAX_EVENTS_PER_WAIT + 10;
    EventLoop            loop;
    os::Notifier         notifiers[COUNT];
    U64                  events = 0;
    coroutine::WaitQueue arrived;
    EventWatcher         watcher{loop, event_loop::OnEventFunctor{[&](const os::PollEvent& event) {
                             for (os::Notifier& notifier : notifiers) {
                                 if (notifier.read == event.file_or_socket) {
                                     os::drain_notifier(notifier);
                                 }
                             }
                             events++;
                             coroutine::wake_all(arrived);
                         }}};
    for (os::Notifier& notifier : notifiers) {
        event_loop::watch(watcher, notifier.read);
        os::signal_notify_safe(notifier);
    }
    event_loop::run(loop, coroutine::wait(arrived, [&events] { return events >= COUNT; }));
    CHECK(events == COUNT);
}

TEST_CASE("a moved watcher keeps watching", "[plexdb.event_loop]") {
    EventLoop    loop;
    Signal       signal{loop};
    EventWatcher moved{move(signal.watcher)};
    EventWatcher assigned;
    assigned = move(moved);
    os::signal_notify_safe(signal.notifier);
    event_loop::run(loop, wait(signal));
    CHECK(signal.count == 1);
}

TEST_CASE("a file no longer watched gives no event, even one already returned", "[plexdb.event_loop]") {
    EventLoop    loop;
    os::Notifier notifiers[2];
    U64          events = 0;
    EventWatcher watcher;
    watcher = EventWatcher{loop, event_loop::OnEventFunctor{[&](const os::PollEvent& event) {
                               events++;
                               bool first = event.file_or_socket == notifiers[0].read;
                               os::drain_notifier(notifiers[first ? 0 : 1]);
                               event_loop::unwatch(watcher, notifiers[first ? 1 : 0].read);
                           }}};
    Signal last{loop};
    for (os::Notifier& notifier : notifiers) {
        event_loop::watch(watcher, notifier.read);
        os::signal_notify_safe(notifier);
    }
    os::signal_notify_safe(last.notifier);
    event_loop::run(loop, wait(last));
    CHECK(events == 1);
}

TEST_CASE("a coroutine woken before the loop sleeps runs first", "[plexdb.event_loop]") {
    EventLoop            loop;
    Signal               quiet{loop};
    coroutine::WaitQueue queue;
    EventWatcher         watcher{loop, {}, event_loop::BeforeWaitFunctor{[&queue] {
                             coroutine::wake_all(queue);
                         }}};
    auto                 waits = [&queue]() -> coroutine::Task<> {
        co_await coroutine::wait(queue);
    };
    event_loop::run(loop, waits());
    CHECK(quiet.count == 0);
}

#if PLEXDB_DEBUG
TEST_CASE("waiting for a watcher that is gone is an error, not a sleep", "[plexdb.event_loop]") {
    ThrowingAsserts      asserts;
    EventLoop            loop;
    coroutine::WaitQueue queue;
    {
        Signal gone{loop};
    }
    auto waits = [&queue]() -> coroutine::Task<> {
        co_await coroutine::wait(queue);
    };
    CHECK_THROWS_AS(event_loop::run(loop, waits()), AssertFailed);
}
#endif
