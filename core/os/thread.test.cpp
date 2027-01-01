#include <catch2/catch_test_macros.hpp>
#include <atomic>

import plexdb.base;
import plexdb.os;
import plexdb.threads;

using namespace plexdb;

TEST_CASE("a signal handled by a thread that waits for a semaphore does not end its wait", "[plexdb.os.thread]") {
    constexpr int SIGNALS = 20;

    static std::atomic<int> handled;
    handled = 0;
    // @note the test runner restores its own handlers after the test
    os::signal_register_kill([](os::Signal) { handled++; });

    threads::Semaphore available{0}, returned{0}, may_exit{0};
    std::atomic<bool>  has_returned = false;
    threads::Thread    waiter       = threads::launch("waiter", [&]() {
        available.wait();
        has_returned = true;
        returned.signal();
        may_exit.wait();
    });
    for (int sent = 1; sent <= SIGNALS && !has_returned; sent++) {
        os::sleep_ms(1);
        os::signal_send_to_thread(waiter.handle, os::Signal::Kill);
        while (handled < sent && !has_returned) {
            os::sleep_ms(1);
        }
    }
    os::sleep_ms(10);
    CHECK_FALSE(has_returned);

    available.signal();
    returned.wait();
    may_exit.signal();
}
