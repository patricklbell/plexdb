#include <catch2/catch_test_macros.hpp>
#include <coroutine>

import plexdb.base;
import plexdb.os;
import plexdb.os.shims;
import plexdb.test.random;
import plexdb.test.sim_disk;
import plexdb.test.sim_io;
import plexdb.test.throwing_asserts;

using namespace plexdb;

TEST_CASE("every clock follows simulated time", "[plexdb.os.shims]") {
    SimStorage storage;
    S64        monotonic_us = os::monotonic_us();
    U64        unix_ms      = os::unix_ms_now();
    S64        unix_us      = os::unix_us_now();
    S64        midnight_ns  = os::unix_ns_since_midnight_now();
    S64        days         = os::unix_days_now();
    REQUIRE(os::monotonic_us() == monotonic_us);

    SECTION("a sleep") {
        os::sleep_ms(1500);
        CHECK(os::monotonic_us() == monotonic_us + 1'500'000);
        CHECK(os::unix_ms_now() == unix_ms + 1500);
        CHECK(os::unix_us_now() == unix_us + 1'500'000);
        CHECK(os::unix_ns_since_midnight_now() == midnight_ns + 1'500'000'000);
        CHECK(os::unix_days_now() == days);
    }
    SECTION("a day") {
        storage.io.now_us += 86'400'000'000;
        CHECK(os::unix_days_now() == days + 1);
        CHECK(os::unix_ns_since_midnight_now() == midnight_ns);
    }
}

TEST_CASE("random bytes repeat with their seed", "[plexdb.os.shims]") {
    auto draw = [](U64 seed) {
        SimStorage storage;
        storage.io.entropy = rng_of(seed);
        U64 value          = 0;
        os::random_bytes(reinterpret_cast<U8*>(&value), sizeof(value));
        return value;
    };
    CHECK(draw(1) == draw(1));
    CHECK(draw(1) != draw(2));
}

TEST_CASE("a file call without a shim stops the process", "[plexdb.os.shims]") {
    SimStorage      storage;
    os::Handle      file = sim_file(storage.disk);
    ThrowingAsserts throwing;
    AutoString8     reason;
    U8              byte = 0;
    auto            call = [&](auto f) {
        try {
            f();
        } catch (const AssertFailed& failed) {
            reason = AutoString8(failed.message);
        }
    };
    SECTION("read") {
        call([&]() { os::file_read(file, {.start = 0, .end = 1}, &byte); });
    }
    SECTION("lock") {
        call([&]() { os::file_try_lock(file); });
    }
    SECTION("disable copy on write") {
        call([&]() { os::file_try_disable_cow(file); });
    }
    SECTION("offset") {
        call([&]() { os::file_get_offset(file); });
    }
    CHECK(reason == "a file call on a shimmed handle has no shim");
}

TEST_CASE("files that are not simulated work beside those that are", "[plexdb.os.shims]") {
    SimStorage storage;
    os::File   real{os::file_tmp()};
    os::Handle simulated = sim_file(storage.disk);
    os::file_resize_zero(real, 10);
    os::file_resize_zero(simulated, 20);
    CHECK(os::file_get_stats(real).byte_count == 10);
    CHECK(os::file_get_stats(simulated).byte_count == 20);
}
