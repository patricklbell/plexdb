#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <coroutine>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <csignal>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>

import plexdb.base;
import plexdb.coroutine;
import plexdb.os;
import plexdb.threads;
import plexdb.arena;
import plexdb.aio;
import plexdb.dynamic.containers;
import plexdb.tagged_union;
import plexdb.test.io_backends;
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

    // caps file growth of this process while alive
    struct FileSizeLimit {
        rlimit before{};

        explicit FileSizeLimit(U64 byte_count) {
            signal(SIGXFSZ, SIG_IGN);
            getrlimit(RLIMIT_FSIZE, &before);
            rlimit limit{.rlim_cur = byte_count, .rlim_max = before.rlim_max};
            setrlimit(RLIMIT_FSIZE, &limit);
        }
        ~FileSizeLimit() {
            setrlimit(RLIMIT_FSIZE, &before);
            signal(SIGXFSZ, SIG_DFL);
        }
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
                FileSizeLimit limit{BYTES / 2};
                os::File      file{os::file_open(path, os::WRITE)};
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
                aio::file_resize(ctx, file, BYTES);
                break;
            }
        }
    }

    // what stopped the process, empty on success
    AutoString8 failure_of(IoRunner& runner, Fault fault) {
        AutoString8 path = AutoString8(fmt("plexdb_aio_faults_%llu", (unsigned long long)os::get_process_info()->pid));
        U8          bytes[BYTES]{};
        {
            os::File file{os::file_open(path)};
            os::file_write(file, {.start = 0, .end = BYTES / 2}, bytes);
        }
        AutoString8 reason;
        {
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

    AutoString8 simulated_failure_of(Fault fault, S64 result) {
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
                    aio::file_resize(storage.ctx, file, BYTES);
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
        Fault       fault;
        S64         result; // what the simulator returns in its place
        const char* reason;
    };
    Case c = GENERATE(
        Case{Fault::ShortRead, 2048, "file read was cut short: 2048 of 4096 bytes"},
        Case{Fault::ReadRefused, -EBADF, "file read failed: Bad file descriptor (errno 9)"},
        Case{Fault::ShortWrite, 2048, "file write was cut short: 2048 of 4096 bytes"},
        Case{Fault::WriteRefused, -EBADF, "file write failed: Bad file descriptor (errno 9)"},
        Case{Fault::DeviceFull, -ENOSPC, "file write failed: No space left on device (errno 28)"},
        Case{Fault::SyncRefused, -EINVAL, "file sync failed: Invalid argument (errno 22)"},
        Case{Fault::ResizeRefused, -EINVAL, "file resize failed: Invalid argument (errno 22)"}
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
    // makes the kernel refuse a system call to the calling thread, for the rest of its life
    bool refuse_syscall(U32 number, U32 error) {
        sock_filter code[] = {
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, number, 0, 1),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | error),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        };
        sock_fprog program{.len = 4, .filter = code};
        return prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 && prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0;
    }

    struct RefusedSync {
        bool        ran = false;
        AutoString8 reason;
    };

    void sync_refused(IoBackend backend, U32 syscall_number, U32 error, RefusedSync& out) {
        threads::Context thread_ctx{};
        threads::equip(&thread_ctx);
        threads::Scope scratch = threads::scratch();
        os::Poll       poll{};
        os::File       file{os::file_tmp()};
        os::AIOContext aio_ctx{8, os::aio_notifier_create()};
        if (!aio_ctx || !refuse_syscall(syscall_number, error)) {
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

// @note EAGAIN means "try again", but with nothing in flight no completion ever does
TEST_CASE("a refused system call stops the process with its error", "[plexdb.aio][faults]") {
    struct Case {
        IoBackend   backend;
        U32         syscall_number;
        U32         error;
        const char* reason;
    };
    Case c = GENERATE(
        Case{IoBackend::Sync, SYS_fdatasync, EIO, "file sync failed: Input/output error (errno 5)"},
        Case{IoBackend::Sync, SYS_fdatasync, ENOSPC, "file sync failed: No space left on device (errno 28)"},
        Case{IoBackend::Aio, SYS_io_submit, EIO, "file sync failed: Input/output error (errno 5)"},
        Case{IoBackend::Aio, SYS_io_submit, EAGAIN, "file sync failed: Resource temporarily unavailable (errno 11)"}
    );
    RefusedSync result;
    {
        ThrowingAsserts throwing;
        threads::Thread thread = threads::launch("refused", [&]() { sync_refused(c.backend, c.syscall_number, c.error, result); });
    }
    if (!result.ran) {
        SKIP("Linux AIO or seccomp unavailable");
    }
    CAPTURE(result.reason);
    CHECK(result.reason == c.reason);
}
