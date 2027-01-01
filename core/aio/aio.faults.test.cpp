#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <coroutine>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/syscall.h>

#if __has_feature(address_sanitizer)
#include <sanitizer/lsan_interface.h>
#endif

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
            // @note the operation never ends, so the thread whose scheduler counts it does
            threads::Thread thread = threads::launch("stopped", [&]() {
                threads::Context thread_ctx{};
                threads::equip(&thread_ctx);
#if __has_feature(address_sanitizer)
                __lsan::ScopedDisabler abandoned;
#endif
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
            });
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
    CAPTURE(reason);
    const char* expected = "";
    switch (fault) {
        case Fault::ShortRead:
            expected = "file read was cut short: 2048 of 4096 bytes";
            break;
        case Fault::ReadRefused:
            expected = "file read failed: Bad file descriptor (errno 9)";
            break;
        case Fault::WriteRefused:
            expected = "file write failed: Bad file descriptor (errno 9)";
            break;
        case Fault::SyncRefused:
            expected = "file sync failed: Invalid argument (errno 22)";
            break;
    }
    CHECK(reason == expected);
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

    void sync_refused(Backend backend, U32 syscall_number, U32 error, RefusedSync& out) {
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
        if (backend == Backend::Sync) {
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
        Backend     backend;
        U32         syscall_number;
        U32         error;
        const char* reason;
    };
    Case c = GENERATE(
        Case{Backend::Sync, SYS_fsync, EIO, "file sync failed: Input/output error (errno 5)"},
        Case{Backend::Sync, SYS_fsync, ENOSPC, "file sync failed: No space left on device (errno 28)"},
        Case{Backend::Aio, SYS_io_submit, EIO, "file sync failed: Input/output error (errno 5)"},
        Case{Backend::Aio, SYS_io_submit, EAGAIN, "file sync failed: Resource temporarily unavailable (errno 11)"}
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
