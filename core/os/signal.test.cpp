#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.os;

using namespace plexdb;

// @note the test runner restores its own handlers after each test

TEST_CASE("a crash handler is told which fault it handles, once", "[plexdb.os.signal]") {
    static U64        calls;
    static os::Signal received;
    calls = 0;
    os::signal_register_crash([](os::Signal signal) {
        calls++;
        received = signal;
    });
    U64 raised = 0;
    for (os::Signal signal : {os::Signal::SegmentationFault, os::Signal::BusError, os::Signal::IllegalInstruction, os::Signal::ArithmeticError}) {
        CAPTURE(os::signal_name(signal));
        os::signal_raise(signal);
        CHECK(calls == ++raised);
        CHECK(received == signal);
    }
}

TEST_CASE("a kill handler runs each time the process is asked to stop", "[plexdb.os.signal]") {
    static U64 calls;
    calls = 0;
    os::signal_register_kill([](os::Signal signal) { calls += U64(signal == os::Signal::Kill); });
    os::signal_raise(os::Signal::Kill);
    os::signal_raise(os::Signal::Kill);
    CHECK(calls == 2);
}
