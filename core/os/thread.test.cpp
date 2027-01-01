#include <catch2/catch_test_macros.hpp>
#include <atomic>

#include <pthread.h>
#include <signal.h>

import plexdb.base;
import plexdb.os;
import plexdb.threads;

using namespace plexdb;

TEST_CASE("a signal handled by a thread that waits for a semaphore does not end its wait", "[plexdb.os.thread]") {
    constexpr int SIGNALS = 20;

    static std::atomic<int> handled;
    handled = 0;
    struct sigaction action{};
    struct sigaction previous{};
    action.sa_handler = [](int) {
        handled++;
    };
    REQUIRE(sigaction(SIGUSR2, &action, &previous) == 0);

    threads::Semaphore started{0}, available{0}, returned{0}, may_exit{0};
    pthread_t          waiter;
    std::atomic<bool>  has_returned = false;
    threads::Thread    thread       = threads::launch("waiter", [&]() {
        waiter = pthread_self();
        started.signal();
        available.wait();
        has_returned = true;
        returned.signal();
        may_exit.wait();
    });
    started.wait();
    for (int sent = 1; sent <= SIGNALS && !has_returned; sent++) {
        os::sleep_ms(1);
        pthread_kill(waiter, SIGUSR2);
        while (handled < sent && !has_returned) {
            os::sleep_ms(1);
        }
    }
    os::sleep_ms(10);
    CHECK_FALSE(has_returned);

    available.signal();
    returned.wait();
    may_exit.signal();
    thread = {};
    sigaction(SIGUSR2, &previous, nullptr);
}
