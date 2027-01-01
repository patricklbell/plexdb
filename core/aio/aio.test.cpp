#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <coroutine>

import plexdb.base;
import plexdb.coroutine;
import plexdb.os;
import plexdb.os.uring;
import plexdb.threads;
import plexdb.arena;
import plexdb.aio;
import plexdb.dynamic.containers;

using namespace plexdb;

namespace {
    coroutine::Task<> write_then_read(aio::FileIOContext& ctx, os::Handle file, DynamicArray<U8>& out, const DynamicArray<U8>& in) {
        Rng1U64 rng{.start = 4096, .end = 4096 + in.length};
        co_await aio::file_write(ctx, file, rng, in.ptr);
        co_await aio::file_read(ctx, file, rng, out.ptr);
    }

    // writes and reads back regions of its own, each of a different length
    coroutine::Task<> exercise_regions(aio::FileIOContext* ctx, os::Handle file, U64 region, U64 region_bytes, U64* mismatches) {
        for (U64 round = 1; round <= 100; round++) {
            DynamicArray<U8> in;
            DynamicArray<U8> out;
            resize(in, 1 + (region * 977 + round * 33331) * 7919 % region_bytes);
            resize(out, in.length);
            for (U64 i = 0; i < in.length; i++) {
                in[i] = U8(i * 7 + i / 4096 + region * 31 + round);
            }
            Rng1U64 rng{.start = region * region_bytes, .end = region * region_bytes + in.length};
            co_await aio::file_write(*ctx, file, rng, in.ptr);
            co_await aio::file_read(*ctx, file, rng, out.ptr);
            *mismatches += U64(os::memory_compare(in.ptr, out.ptr, in.length) != 0);
        }
    }

    coroutine::Task<> exercise_many_regions(aio::FileIOContext* ctx, os::Handle file, U64 region_bytes, U64* mismatches) {
        coroutine::JobSet jobs;
        for (U64 region = 0; region < 24; region++) {
            coroutine::start(jobs, exercise_regions(ctx, file, region, region_bytes, mismatches));
        }
        co_await coroutine::join(jobs);
    }

    // `buf` is overwritten as soon as the operation using it is cancelled
    coroutine::Task<> cancel_in_flight(aio::FileIOContext* ctx, os::Handle file, Rng1U64 rng, U8* buf, bool* read_reached_buf) {
        U64               byte_count = rng.end - rng.start;
        coroutine::JobSet job;
        os::memory_set(buf, 0xAA, byte_count);
        coroutine::start(job, aio::file_write(*ctx, file, rng, buf));
        co_await coroutine::yield();
        coroutine::cancel(job);
        os::memory_set(buf, 0xBB, byte_count);
        co_await aio::file_sync(*ctx, file);

        coroutine::start(job, aio::file_read(*ctx, file, rng, buf));
        co_await coroutine::yield();
        coroutine::cancel(job);
        os::memory_set(buf, 0xBB, byte_count);
        co_await aio::file_sync(*ctx, file);
        for (U64 i = 0; i < byte_count; i++) {
            *read_reached_buf |= buf[i] != 0xBB;
        }
    }
}

TEST_CASE("uring file reads and writes larger than one ring buffer are split across buffers", "[plexdb.aio]") {
    if (!uring::get_ring_settings().available) {
        SKIP("io_uring unavailable");
    }
    constexpr U64 BUFFER_SIZE = 4096;
    uring::Ring   ring{os::zero_handle(), 8, BUFFER_SIZE, 8};
    if (!ring || os::is_zero_handle(ring.event_fd)) {
        SKIP("could not create an io_uring ring");
    }
    REQUIRE(ring.buffer_size == BUFFER_SIZE);

    threads::Scope sc = threads::scratch();
    os::Poll       poll{};
    auto [ctx, consumer] = aio::create_uring_async_file_io_context(&ring, *sc.arena, poll);

    AutoString8 path = AutoString8(fmt("plexdb_aio_test_%llu", (unsigned long long)os::get_process_info()->pid));
    {
        os::File file{os::file_open(path)};

        // more chunks than buffers, with a partial last chunk
        DynamicArray<U8> in;
        DynamicArray<U8> out;
        resize(in, 16 * BUFFER_SIZE + 100);
        resize(out, in.length);
        for (U64 i = 0; i < in.length; i++) {
            in[i] = U8(i * 31 + i / 4096);
        }
        aio::run(poll, write_then_read(ctx, file, out, in), consumer);
        CHECK(os::memory_compare(in.ptr, out.ptr, in.length) == 0);
    }
    os::file_delete(path);
}

TEST_CASE("concurrent operations larger than one ring buffer keep their own chunks", "[plexdb.aio]") {
    if (!uring::get_ring_settings().available) {
        SKIP("io_uring unavailable");
    }
    constexpr U64 BUFFER_SIZE = 4096;
    uring::Ring   ring{os::zero_handle(), 8, BUFFER_SIZE, 8};
    if (!ring || os::is_zero_handle(ring.event_fd)) {
        SKIP("could not create an io_uring ring");
    }
    threads::Scope sc = threads::scratch();
    os::Poll       poll{};
    auto [ctx, consumer] = aio::create_uring_async_file_io_context(&ring, *sc.arena, poll);
    os::File file{os::file_tmp()};
    U64      mismatches = 0;
    aio::run(poll, exercise_many_regions(&ctx, file, 64 * BUFFER_SIZE, &mismatches), consumer);
    CHECK(mismatches == 0);
}

TEST_CASE("a cancelled file operation no longer uses the caller's buffer", "[plexdb.aio]") {
    constexpr U64  BYTES     = 4096;
    bool           use_uring = GENERATE(false, true);
    threads::Scope sc        = threads::scratch();
    os::Poll       poll{};
    os::File       file{os::file_tmp()};
    U8             buf[BYTES];
    U8             written[BYTES];
    bool           read_reached_buf = false;
    Rng1U64        rng{.start = 0, .end = BYTES};
    if (use_uring) {
        uring::Ring ring{os::zero_handle(), 8, BYTES, 8};
        if (!uring::get_ring_settings().available || !ring || os::is_zero_handle(ring.event_fd)) {
            SKIP("io_uring unavailable");
        }
        auto [ctx, consumer] = aio::create_uring_async_file_io_context(&ring, *sc.arena, poll);
        aio::run(poll, cancel_in_flight(&ctx, file, rng, buf, &read_reached_buf), consumer);
    } else {
        os::AIOContext aio_ctx{8, os::aio_notifier_create()};
        if (!aio_ctx) {
            SKIP("Linux AIO unavailable");
        }
        auto [ctx, consumer] = aio::create_aio_async_file_io_context(&aio_ctx, *sc.arena, poll);
        aio::run(poll, cancel_in_flight(&ctx, file, rng, buf, &read_reached_buf), consumer);
    }
    CHECK_FALSE(read_reached_buf);
    os::file_read(file, rng, written);
    for (U8 byte : written) {
        REQUIRE(byte == 0xAA);
    }
}
