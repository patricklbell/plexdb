#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <coroutine>

import plexdb.base;
import plexdb.coroutine;
import plexdb.os;
import plexdb.threads;
import plexdb.arena;
import plexdb.aio;
import plexdb.dynamic.containers;
import plexdb.tagged_union;
import plexdb.test.io_backends;
import plexdb.test.os_faults;
import plexdb.test.pager_helpers;
import plexdb.test.sim_disk;
import plexdb.test.sim_io;
import plexdb.test.throwing_asserts;

using namespace plexdb;

namespace {
    constexpr U64 BYTES = 4096;

    enum class Fault {
        ShortRead,    // the file ends inside the range
        ReadRefused,  // the handle is not open for reading
        ShortWrite,   // file may not grow over the whole range
        WriteRefused, // the handle is not open for writing
        DeviceFull,
        SyncRefused,   // handle cannot be synced
        ResizeRefused, // the handle is not open for writing
    };

    coroutine::Task<> cause(aio::FileIOContext& ctx, Fault fault, const AutoString8& path, U8* bytes) {
        const Rng1U64 range{.start = 0, .end = BYTES};
        switch (fault) {
            case Fault::ShortRead: {
                os::File file{os::file_open(path, os::READ)};
                co_await aio::file_read(ctx, file, range, bytes);
                break;
            }
            case Fault::ReadRefused: {
                os::File file{os::file_open(path, os::WRITE)};
                co_await aio::file_read(ctx, file, range, bytes);
                break;
            }
            case Fault::ShortWrite: {
                os::File file{os::file_open(path, os::WRITE)};
                co_await aio::file_write(ctx, file, range, bytes);
                break;
            }
            case Fault::WriteRefused: {
                os::File file{os::file_open(path, os::READ)};
                co_await aio::file_write(ctx, file, range, bytes);
                break;
            }
            case Fault::DeviceFull: {
                os::File file{os::file_open("/dev/full", os::WRITE)};
                co_await aio::file_write(ctx, file, range, bytes);
                break;
            }
            case Fault::SyncRefused: {
                os::Notifier unsyncable;
                co_await aio::file_sync(ctx, unsyncable.read);
                break;
            }
            case Fault::ResizeRefused: {
                os::File file{os::file_open(path, os::READ)};
                os::file_resize_zero(file, BYTES);
                break;
            }
        }
    }

    // what stopped the process, empty on success
    AutoString8 failure_of(IoRunner& runner, Fault fault) {
        AutoString8 path = AutoString8(fmt("plexdb_aio_faults_%llu", U64(os::get_process_info()->pid)));
        U8          bytes[BYTES]{};
        {
            os::File file{os::file_open(path)};
            os::file_write(file, {.start = 0, .end = BYTES / 2}, bytes);
        }
        AutoString8 reason;
        {
            // @note not in the coroutine, which is never destroyed once the process has stopped
            Optional<FileSizeLimit> limit;
            if (fault == Fault::ShortWrite) {
                limit.emplace(BYTES / 2);
            }
            ThrowingAsserts throwing;
            try {
                run_io(runner, cause(runner.ctx, fault, path, bytes));
            } catch (const AssertFailed& failed) {
                reason = AutoString8(failed.message);
            }
        }
        os::file_delete(path);
        return reason;
    }

    AutoString8 simulated_failure_of(Fault fault, os::FileResult result) {
        SimStorage storage;
        os::Handle file = sim_file(storage.disk);
        U8         bytes[BYTES]{};
        coroutine::run(aio::file_write(storage.ctx, file, {.start = 0, .end = BYTES}, bytes));
        storage.io.results = [result](const SimOp&) {
            return result;
        };

        ThrowingAsserts throwing;
        try {
            switch (fault) {
                case Fault::ShortRead:
                case Fault::ReadRefused:
                    coroutine::run(aio::file_read(storage.ctx, file, {.start = 0, .end = BYTES}, bytes));
                    break;
                case Fault::ShortWrite:
                case Fault::WriteRefused:
                case Fault::DeviceFull:
                    coroutine::run(aio::file_write(storage.ctx, file, {.start = 0, .end = BYTES}, bytes));
                    break;
                case Fault::SyncRefused:
                    coroutine::run(aio::file_sync(storage.ctx, file));
                    break;
                case Fault::ResizeRefused:
                    os::file_resize_zero(file, BYTES);
                    break;
            }
        } catch (const AssertFailed& failed) {
            return AutoString8(failed.message);
        }
        return {};
    }
}

// @invariant an operation that did not do all it was asked never completes: no caller checks
TEST_CASE("a file operation that fails or is cut short stops the process", "[plexdb.aio][directed][faults]") {
    struct Case {
        Fault          fault;
        os::FileResult result; // what the simulator returns in its place
        const char*    reason;
    };
    Case c = GENERATE(
        Case{Fault::ShortRead, {.byte_count = 2048}, "file read was cut short: 2048 of 4096 bytes"},
        Case{Fault::ReadRefused, {.error = os::FileError::InvalidHandle}, "file read failed: the file is not open for this"},
        Case{Fault::ShortWrite, {.byte_count = 2048}, "file write was cut short: 2048 of 4096 bytes"},
        Case{Fault::WriteRefused, {.error = os::FileError::InvalidHandle}, "file write failed: the file is not open for this"},
        Case{Fault::DeviceFull, {.error = os::FileError::NoSpace}, "file write failed: no space left on the device"},
        Case{Fault::SyncRefused, {.error = os::FileError::InvalidArgument}, "file sync failed: invalid argument"},
        Case{Fault::ResizeRefused, {.error = os::FileError::InvalidArgument}, "file resize failed: invalid argument"}
    );
    IoBackend backend = GENERATE(IoBackend::Sync, IoBackend::Aio, IoBackend::Uring, IoBackend::Sim);
    INFO(name_of(backend));
    if (backend == IoBackend::Sim) {
        CHECK(simulated_failure_of(c.fault, c.result) == c.reason);
        return;
    }
    if (backend == IoBackend::Aio && c.fault == Fault::DeviceFull) {
        SKIP("Linux AIO refuses devices");
    }
    AutoString8 reason;
    if (!with_backend(backend, [&](IoRunner& runner) { reason = failure_of(runner, c.fault); })) {
        SKIP("unavailable");
    }
    CHECK(reason == c.reason);
}

namespace {
    struct RefusedSync {
        bool        ran = false;
        AutoString8 reason;
    };

    void sync_refused(IoBackend backend, SystemCall call, os::FileError error, RefusedSync& out) {
        threads::Context thread_ctx{};
        threads::equip(&thread_ctx);
        threads::Scope scratch = threads::scratch();
        os::Poll       poll{};
        os::File       file{os::file_tmp()};
        os::AIOContext aio_ctx{8, os::aio_notifier_create()};
        if (!aio_ctx || !refuse(call, error)) {
            return;
        }
        out.ran              = true;
        auto [ctx, consumer] = aio::create_aio_async_file_io_context(&aio_ctx, *scratch.arena, poll);
        if (backend == IoBackend::Sync) {
            ctx      = aio::create_sync_file_io_context();
            consumer = {};
        }
        try {
            aio::run(poll, aio::file_sync(ctx, file), consumer);
        } catch (const AssertFailed& failed) {
            out.reason = AutoString8(failed.message);
        }
    }
}

// @note WouldBlock means "try again", but with nothing in flight no completion ever does
TEST_CASE("a refused system call stops the process with its error", "[plexdb.aio][faults]") {
    struct Case {
        IoBackend     backend;
        SystemCall    call;
        os::FileError error;
        const char*   reason;
    };
    Case c = GENERATE(
        Case{IoBackend::Sync, SystemCall::FileSync, os::FileError::Device, "file sync failed: the storage device failed"},
        Case{IoBackend::Sync, SystemCall::FileSync, os::FileError::NoSpace, "file sync failed: no space left on the device"},
        Case{IoBackend::Aio, SystemCall::AioSubmit, os::FileError::Device, "file sync failed: the storage device failed"},
        Case{IoBackend::Aio, SystemCall::AioSubmit, os::FileError::WouldBlock, "file sync failed: temporarily unavailable"}
    );
    RefusedSync result;
    {
        ThrowingAsserts throwing;
        threads::Thread thread = threads::launch("refused", [&]() { sync_refused(c.backend, c.call, c.error, result); });
    }
    if (!result.ran) {
        SKIP("Linux AIO or seccomp unavailable");
    }
    CAPTURE(result.reason);
    CHECK(result.reason == c.reason);
}
