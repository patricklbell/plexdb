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
