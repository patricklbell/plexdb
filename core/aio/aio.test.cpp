#include <catch2/catch_test_macros.hpp>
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

    // cancels a short delay, then waits out a longer one
    coroutine::Task<> cancel_then_delay(aio::FileIOContext& ctx, os::Handle file, U64 short_us, U64 long_us, S64* took_us) {
        U8 byte = 0;
        {
            coroutine::JobSet cancelled;
            coroutine::spawn(cancelled, ctx.delay(short_us));
            // @note suspends, so that the delay starts
            co_await aio::file_read(ctx, file, Rng1U64{.start = 0, .end = 1}, &byte);
        }
        S64 start = os::monotonic_us();
        co_await ctx.delay(long_us);
        *took_us = os::monotonic_us() - start;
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

TEST_CASE("a cancelled uring delay does not end the next one", "[plexdb.aio]") {
    if (!uring::get_ring_settings().available) {
        SKIP("io_uring unavailable");
    }
    uring::Ring ring{os::zero_handle(), 8, 4096, 8};
    if (!ring || os::is_zero_handle(ring.event_fd)) {
        SKIP("could not create an io_uring ring");
    }

    threads::Scope sc = threads::scratch();
    os::Poll       poll{};
    auto [ctx, consumer] = aio::create_uring_async_file_io_context(&ring, *sc.arena, poll);
    REQUIRE(ctx.delay);

    os::File file{os::file_tmp()};
    U8       byte = 1;
    os::file_write(file, Rng1U64{.start = 0, .end = 1}, &byte);
    S64 took_us = 0;
    aio::run(poll, cancel_then_delay(ctx, file, 20'000, 60'000, &took_us), consumer);
    CHECK(took_us >= 60'000);
}
