#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <coroutine>
#include <cstring>

import plexdb.base;
import plexdb.coroutine;
import plexdb.os;
import plexdb.os.uring;
import plexdb.threads;
import plexdb.arena;
import plexdb.aio;
import plexdb.dynamic.containers;
import plexdb.tagged_union;
import plexdb.test.throwing_asserts;

using namespace plexdb;

namespace {
    constexpr U64 BYTES = 4096;

    enum class Backend {
        Sync,
        Aio,
        Uring,
    };

    enum class Fault {
        ShortRead,    // the file ends inside the range
        ReadRefused,  // the handle is not open for reading
        WriteRefused, // the handle is not open for writing
        SyncRefused,  // the handle cannot be synced
    };

    // what stopped the process, or empty when the operation reported success
    AutoString8 failure_of(aio::FileIOContext& ctx, os::Poll& poll, aio::EventConsumer& consumer, Fault fault) {
        AutoString8 path = AutoString8(fmt("plexdb_aio_faults_%llu", (unsigned long long)os::get_process_info()->pid));
        U8          bytes[BYTES]{};
        {
            os::File file{os::file_open(path)};
            os::file_write(file, {.start = 0, .end = BYTES / 2}, bytes);
        }
        AutoString8 reason;
        {
            os::File        read_only{os::file_open(path, os::READ)};
            os::File        write_only{os::file_open(path, os::WRITE)};
            os::Notifier    unsyncable;
            ThrowingAsserts throwing;
            const Rng1U64   range{.start = 0, .end = BYTES};
            try {
                switch (fault) {
                    case Fault::ShortRead:
                        aio::run(poll, aio::file_read(ctx, read_only, range, bytes), consumer);
                        break;
                    case Fault::ReadRefused:
                        aio::run(poll, aio::file_read(ctx, write_only, range, bytes), consumer);
                        break;
                    case Fault::WriteRefused:
                        aio::run(poll, aio::file_write(ctx, read_only, range, bytes), consumer);
                        break;
                    case Fault::SyncRefused:
                        aio::run(poll, aio::file_sync(ctx, unsyncable.read), consumer);
                        break;
                }
            } catch (const AssertFailed& failed) {
                reason = AutoString8(failed.message);
            }
        }
        os::file_delete(path);
        return reason;
    }
}

// @invariant an operation that did not do all it was asked never completes: no caller checks
TEST_CASE("a file operation that fails or is cut short stops the process", "[plexdb.aio][faults]") {
    Backend backend = GENERATE(Backend::Sync, Backend::Aio, Backend::Uring);
    Fault   fault   = GENERATE(Fault::ShortRead, Fault::ReadRefused, Fault::WriteRefused, Fault::SyncRefused);
    CAPTURE(int(backend), int(fault));

    threads::Scope scratch = threads::scratch();
    os::Poll       poll{};
    AutoString8    reason;
    switch (backend) {
        case Backend::Sync: {
            aio::FileIOContext ctx = aio::create_sync_file_io_context();
            aio::EventConsumer consumer{};
            reason = failure_of(ctx, poll, consumer, fault);
            break;
        }
        case Backend::Aio: {
            os::AIOContext aio_ctx{8, os::aio_notifier_create()};
            if (!aio_ctx) {
                SKIP("Linux AIO unavailable");
            }
            auto [ctx, consumer] = aio::create_aio_async_file_io_context(&aio_ctx, *scratch.arena, poll);
            reason               = failure_of(ctx, poll, consumer, fault);
            break;
        }
        case Backend::Uring: {
            if (!uring::get_ring_settings().available) {
                SKIP("io_uring unavailable");
            }
            uring::Ring ring{os::zero_handle(), 8, BYTES, 8};
            if (!ring || os::is_zero_handle(ring.event_fd)) {
                SKIP("could not create an io_uring ring");
            }
            auto [ctx, consumer] = aio::create_uring_async_file_io_context(&ring, *scratch.arena, poll);
            reason               = failure_of(ctx, poll, consumer, fault);
            break;
        }
    }
    CHECK(reason.length > 0);
}
