module;
#include <errno.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <signal.h>
#include <stddef.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>

module plexdb.test.os_faults;

import plexdb.base;
import plexdb.os;

using namespace plexdb;

static U64 limit_file_size(U64 byte_count) {
    rlimit limit{};
    getrlimit(RLIMIT_FSIZE, &limit);
    U64 previous   = limit.rlim_cur;
    limit.rlim_cur = byte_count;
    setrlimit(RLIMIT_FSIZE, &limit);
    return previous;
}

FileSizeLimit::FileSizeLimit(U64 byte_count) {
    signal(SIGXFSZ, SIG_IGN);
    previous = limit_file_size(byte_count);
}

FileSizeLimit::~FileSizeLimit() {
    limit_file_size(previous);
    signal(SIGXFSZ, SIG_DFL);
}

static U32 number_of(SystemCall call) {
    switch (call) {
        case SystemCall::FileSync:
            return SYS_fdatasync;
        case SystemCall::AioSubmit:
            return SYS_io_submit;
    }
    return 0;
}

static U32 errno_of(os::FileError error) {
    switch (error) {
        case os::FileError::Device:
            return EIO;
        case os::FileError::NoSpace:
            return ENOSPC;
        case os::FileError::WouldBlock:
            return EAGAIN;
        default:
            break;
    }
    assert_true_always(false, "no errno is listed for this error");
    return 0;
}

bool refuse(SystemCall call, os::FileError error) {
    sock_filter code[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, number_of(call), 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | errno_of(error)),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    sock_fprog program{.len = 4, .filter = code};
    return prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 && prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0;
}
