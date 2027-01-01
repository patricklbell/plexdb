module;
#include <errno.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <signal.h>
#include <stddef.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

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

static int g_result = -1; // where a child process writes its result

[[noreturn]] static void end_child(String8 result) {
    bool sent = write(g_result, result.data, result.length) == S64(result.length);
    _exit(sent ? 0 : 1);
}

AutoString8 in_child_process(const AutoFunctor<AutoString8()>& body) {
    int ends[2];
    assert_true_always(pipe(ends) == 0, "cannot create a pipe");
    pid_t child = fork();
    assert_true_always(child >= 0, "cannot fork");
    if (child == 0) {
        g_result = ends[1];
        set_assert_handler([](const char* message, const char*, const char*, unsigned) { end_child(message); });
        end_child(body());
    }
    close(ends[1]);
    AutoString8 result;
    char        part[4_kb];
    for (S64 count = read(ends[0], part, sizeof(part)); count > 0; count = read(ends[0], part, sizeof(part))) {
        result = result + String8{part, U64(count)};
    }
    close(ends[0]);
    int status = 0;
    waitpid(child, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return fmt("the child process ended with status %d", status);
    }
    return result;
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
