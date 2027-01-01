#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <coroutine>

import plexdb.base;
import plexdb.coroutine;
import plexdb.os;
import plexdb.aio;
import plexdb.dynamic.containers;
import plexdb.test.io_backends;
import plexdb.test.random;
import plexdb.test.sim_disk;
import plexdb.test.sim_io;

using namespace plexdb;

namespace {
    // a file of the backend's kind, gone at the end of the test
    struct TestFile {
        os::File   real;
        os::Handle handle;

        explicit TestFile(IoRunner& runner)
            : real(runner.sim ? os::zero_handle() : os::file_tmp())
            , handle(runner.sim ? sim_file(runner.sim->disk) : static_cast<os::Handle>(real)) {
        }
    };

    bool same_bytes(const U8* a, const U8* b, U64 count) {
        return os::memory_compare(a, b, count) == 0;
    }

    coroutine::Task<> write_then_read(aio::FileIOContext& ctx, os::Handle file, DynamicArray<U8>& out, const DynamicArray<U8>& in) {
        Rng1U64 rng{.start = 4096, .end = 4096 + in.length};
        co_await aio::file_write(ctx, file, rng, in.ptr);
        co_await aio::file_read(ctx, file, rng, out.ptr);
    }

    coroutine::Task<> sync_many(aio::FileIOContext& ctx, os::Handle file, U64 count) {
        coroutine::JobSet syncs;
        for (U64 i = 0; i < count; i++) {
            coroutine::spawn(syncs, aio::file_sync(ctx, file));
        }
        co_await coroutine::join_all(syncs);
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
        S64 start = ctx.now_us();
        co_await ctx.delay(long_us);
        *took_us = ctx.now_us() - start;
    }

    constexpr U64 REGION_BYTES = 16 * BACKEND_BUFFER_BYTES;

    // Reads, writes and syncs at random in its own part of the file, which `model` mirrors.
    // Reports the first read that returns something else.
    coroutine::Task<> random_client(aio::FileIOContext& ctx, os::Handle file, U64 region, U64 seed, U8* model, AutoString8* problem) {
        constexpr U64 OPS = 40;
        SimRng        rng = rng_of(seed);
        for (U64 i = 0; i < OPS && problem->length == 0; i++) {
            U64              start  = below(rng, REGION_BYTES);
            U64              limit  = one_in(rng, 2) ? 100 : REGION_BYTES;
            U64              length = 1 + below(rng, min(REGION_BYTES - start, limit));
            Rng1U64          range{.start = region * REGION_BYTES + start, .end = region * REGION_BYTES + start + length};
            DynamicArray<U8> bytes;
            resize(bytes, length);
            U64 kind = below(rng, 8);
            if (kind == 0) {
                co_await aio::file_sync(ctx, file);
            } else if (kind < 4) {
                for (U8& byte : bytes) {
                    byte = U8(next(rng));
                }
                co_await aio::file_write(ctx, file, range, bytes.ptr);
                os::memory_copy(model + start, bytes.ptr, length);
            } else {
                co_await aio::file_read(ctx, file, range, bytes.ptr);
                if (!same_bytes(bytes.ptr, model + start, length)) {
                    *problem = fmt("operation %llu of client %llu read other bytes from [%llu, %llu) than it wrote", i, region, range.start, range.end);
                }
            }
        }
    }

    coroutine::Task<> random_clients(aio::FileIOContext& ctx, os::Handle file, U64 clients, U64 seed, DynamicArray<U8>& model, AutoString8* problem) {
        coroutine::JobSet running;
        for (U64 c = 0; c < clients; c++) {
            coroutine::spawn(running, random_client(ctx, file, c, seed * 1000 + c, model.ptr + c * REGION_BYTES, problem));
        }
        co_await coroutine::join_all(running);
    }
}

TEST_CASE("file reads and writes larger than one buffer are whole", "[plexdb.aio][directed]") {
    IoBackend backend = GENERATE(from_range(IO_BACKENDS));
    INFO(name_of(backend));
    bool ran = with_backend(backend, [](IoRunner& runner) {
        TestFile         file{runner};
        DynamicArray<U8> in;
        DynamicArray<U8> out;
        // more chunks than buffers, with a partial last chunk
        resize(in, 2 * BACKEND_QUEUE_DEPTH * BACKEND_BUFFER_BYTES + 100);
        resize(out, in.length);
        for (U64 i = 0; i < in.length; i++) {
            in[i] = U8(i * 31 + i / 4096);
        }
        run_io(runner, write_then_read(runner.ctx, file.handle, out, in));
        CHECK(same_bytes(in.ptr, out.ptr, in.length));
    });
    if (!ran) {
        SKIP("unavailable");
    }
}

TEST_CASE("more syncs than the queue holds all complete", "[plexdb.aio][directed]") {
    IoBackend backend = GENERATE(from_range(IO_BACKENDS));
    INFO(name_of(backend));
    bool ran = with_backend(backend, [](IoRunner& runner) {
        TestFile file{runner};
        run_io(runner, sync_many(runner.ctx, file.handle, 100));
    });
    if (!ran) {
        SKIP("unavailable");
    }
}

TEST_CASE("a cancelled delay does not end the next one", "[plexdb.aio][directed]") {
    IoBackend backend = GENERATE(IoBackend::Uring, IoBackend::Sim);
    INFO(name_of(backend));
    bool ran = with_backend(backend, [](IoRunner& runner) {
        REQUIRE(runner.ctx.delay);
        TestFile file{runner};
        aio::file_resize(runner.ctx, file.handle, 1);
        S64 took_us = 0;
        run_io(runner, cancel_then_delay(runner.ctx, file.handle, 20'000, 60'000, &took_us));
        CHECK(took_us >= 60'000);
    });
    if (!ran) {
        SKIP("unavailable");
    }
}

// also holds the simulator to what the real backends do
TEST_CASE("concurrent file operations agree with memory", "[plexdb.aio][random]") {
    IoBackend backend = GENERATE(from_range(IO_BACKENDS));
    INFO(name_of(backend));
    Seeds seeds = seeds_to_run(10);
    for (U64 seed = seeds.first; seed < seeds.first + seeds.count; seed++) {
        INFO("seed " << seed << ", reproduce with PLEXDB_TEST_SEED=" << seed);
        bool ran = with_backend(backend, [seed](IoRunner& runner) {
            constexpr U64    CLIENTS = 12;
            TestFile         file{runner};
            DynamicArray<U8> model;
            DynamicArray<U8> stored;
            AutoString8      problem;
            resize(model, CLIENTS * REGION_BYTES);
            resize(stored, model.length);
            aio::file_resize(runner.ctx, file.handle, model.length);
            run_io(runner, random_clients(runner.ctx, file.handle, CLIENTS, seed, model, &problem));
            REQUIRE(problem == "");
            run_io(runner, aio::file_read(runner.ctx, file.handle, {.start = 0, .end = model.length}, stored.ptr));
            REQUIRE(same_bytes(stored.ptr, model.ptr, model.length));
        });
        if (!ran) {
            SKIP("unavailable");
        }
    }
}
