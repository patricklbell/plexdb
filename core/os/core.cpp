module;
#include <plexdb/macros/macros.h>
#include <source_location>
#include <plexdb/support/tracy/tracy.hpp>
#if PLEXDB_OS_LINUX
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <signal.h>
#include <linux/aio_abi.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/random.h>
#include <sys/ioctl.h>
#include <linux/fs.h>
#include <sys/file.h>
#endif
#if CORE_ENABLE_TCMALLOC
#include <gperftools/nallocx.h>
#include <gperftools/tcmalloc.h>
#endif

module plexdb.os.core;

import plexdb.os.errors;

#if CORE_ENABLE_SHIMS
import plexdb.os.shims;
#endif

import plexdb.base;

namespace plexdb::os {
    File::File(Handle h)
        : handle(h) {
    }
    File::File(File&& other) noexcept
        : handle(other.handle) {
        other.handle = zero_handle();
    }
    File& File::operator=(File&& other) noexcept {
        if (this != &other) {
            if (!is_zero_handle(this->handle)) {
                file_close(this->handle);
            }

            handle       = other.handle;
            other.handle = zero_handle();
        }

        return *this;
    }
    File::~File() {
        if (!is_zero_handle(this->handle)) {
            file_close(this->handle);
        }
    }
    File::operator Handle() const {
        return this->handle;
    }

#if PLEXDB_OS_LINUX
    // ========================================================================
    // memory
    // ========================================================================
    U8* allocate(U64 byte_count) {
        void* ptr = malloc(byte_count);
        TracyAlloc(ptr, byte_count);
        return reinterpret_cast<U8*>(ptr);
    }
    void deallocate(void* ptr, [[maybe_unused]] U64 byte_count) {
        TracyFree(ptr);
#if CORE_ENABLE_TCMALLOC
        // @profile an assert's arguments are evaluated in release builds too
        if constexpr (k_debug) {
            assert_true(ptr == nullptr || tc_malloc_size(ptr) == tc_nallocx(byte_count, 0), "memory freed with a size it was not allocated with");
        }
        tc_free_sized(ptr, byte_count);
#else
        free(ptr);
#endif
    }
    U8* allocate_zero(U64 byte_count) {
        // @perf
        U8* data = allocate(byte_count);
        memory_zero(data, byte_count);
        return data;
    }
    void* memory_copy(void* dst, const void* src, U64 byte_count) noexcept {
        return __builtin_memcpy(dst, src, byte_count);
    }
    void* memory_move(void* dst, const void* src, U64 byte_count) noexcept {
        return __builtin_memmove(dst, src, byte_count);
    }
    void* memory_zero(void* dst, U64 byte_count) noexcept {
        return __builtin_memset(dst, 0, byte_count);
    }
    void* memory_set(void* dst, U8 value, U64 byte_count) noexcept {
        return __builtin_memset(dst, value, byte_count);
    }
    S32 memory_compare(const void* a, const void* b, U64 byte_count) noexcept {
        return __builtin_memcmp(a, b, byte_count);
    }

    // ========================================================================
    // file
    // ========================================================================
    static Handle fd_to_handle(int fd) {
        assert_true(fd != -1, "invalid linux file descriptor");
        return Handle{.u32 = {static_cast<U32>(fd)}};
    }
    static int handle_to_fd(Handle handle) {
        assert_true(!is_zero_handle(handle), "invalid file handle");
#if CORE_ENABLE_SHIMS
        assert_true_always(!is_shimmed(handle), "a file call on a shimmed handle has no shim");
#endif
        return static_cast<int>(handle.u32[0]);
    }

    // @note reads errno: call it on what a system call just returned
    static FileResult result_of(S64 returned) {
        return to_file_result(returned == -1 ? -S64(errno) : returned);
    }

    static const char* describe(FileError error) {
        switch (error) {
            case FileError::None:
                return "no error";
            case FileError::InvalidHandle:
                return "the file is not open for this";
            case FileError::InvalidArgument:
                return "invalid argument";
            case FileError::Device:
                return "the storage device failed";
            case FileError::NoSpace:
                return "no space left on the device";
            case FileError::QuotaExceeded:
                return "disk quota exceeded";
            case FileError::TooLarge:
                return "file too large";
            case FileError::ReadOnly:
                return "read-only file system";
            case FileError::NotPermitted:
                return "not permitted";
            case FileError::NotFound:
                return "no such file";
            case FileError::OutOfMemory:
                return "out of memory";
            case FileError::WouldBlock:
                return "temporarily unavailable";
            case FileError::Interrupted:
                return "interrupted";
            case FileError::Unsupported:
                return "not supported";
            case FileError::Other:
                return "unknown error";
        }
        return "";
    }

    void check_io(const char* operation, FileResult result, U64 expected_bytes, std::source_location loc) {
        if (likely(result == FileResult{.byte_count = expected_bytes})) {
            return;
        }
        // @note outlives the call: an assert handler may keep the message
        static thread_local char message[256];
        if (result.error != FileError::None) {
            snprintf(message, sizeof(message), "%s failed: %s", operation, describe(result.error));
        } else {
            snprintf(
                message, sizeof(message), "%s was cut short: %llu of %llu bytes", operation, (unsigned long long)result.byte_count,
                (unsigned long long)expected_bytes
            );
        }
        assert_true_always(false, message, loc);
    }

    Handle file_open(String8 path, AccessFlags flags) {
        int l_flags = O_RDWR;
        if (!(flags & READ)) {
            l_flags = O_WRONLY;
        }
        if (!(flags & WRITE)) {
            l_flags = O_RDONLY;
        }
        l_flags |= O_CREAT;
        if (flags & APPEND) {
            l_flags |= O_APPEND;
        }
        if (flags & TRUNCATE) {
            l_flags |= O_TRUNC;
        }

        mode_t l_mode = S_IRUSR | S_IWUSR;
        if (flags & EXECUTE) {
            l_mode |= S_IXUSR;
        }

        int fd = open(path.c_str(), l_flags, l_mode);
        if (fd == -1) {
            return zero_handle();
        }

        return fd_to_handle(fd);
    }
    Handle file_tmp(bool delete_on_close) {
        char filename[] = "plexdb_XXXXXX";
        int  fd         = mkstemp(filename);
        if (fd == -1) {
            return zero_handle();
        }
        if (delete_on_close) {
            int err = unlink(filename);
            assert_true(err == 0, "tmp file delete error");
        }
        return fd_to_handle(fd);
    }
    void file_close(Handle file) {
        int fd  = handle_to_fd(file);
        int err = close(fd);
        assert_true(err == 0, "file close error"); // @todo
    }
    void file_delete(String8 path) {
        int err = unlink(path.c_str());
        assert_true(err == 0, "file delete error");
    }
    void file_seek(Handle file, U64 offset) {
        assert_true(static_cast<U64>((S64)offset) == offset, "range overflow");
        check_io("file seek", result_of(lseek(handle_to_fd(file), off_t{(S64)offset}, SEEK_SET)), offset);
    }
    void file_read(Handle file, Rng1U64 rng, void* out) {
        assert_true(rng.end > rng.start, "non-positive range");
        U64 byte_count = rng.end - rng.start;
        file_seek(file, rng.start);
        check_io("file read", result_of(read(handle_to_fd(file), out, byte_count)), byte_count);
    }
    void file_write(Handle file, Rng1U64 rng, const void* in) {
        assert_true(rng.end > rng.start, "non-positive range");
        U64 byte_count = rng.end - rng.start;
        file_seek(file, rng.start);
        check_io("file write", result_of(write(handle_to_fd(file), in, byte_count)), byte_count);
    }
    void file_sync(Handle file) {
        check_io("file sync", result_of(fdatasync(handle_to_fd(file))), 0);
    }
    static FileResult try_resize_zero(Handle file, U64 new_byte_count) {
#if CORE_ENABLE_SHIMS
        if (is_shimmed(file)) {
            return shims_of(file).file_resize(file, new_byte_count);
        }
#endif
        assert_true(static_cast<U64>((S64)new_byte_count) == new_byte_count, "range overflow");
        return result_of(ftruncate(handle_to_fd(file), off_t{(S64)new_byte_count}));
    }
    bool file_try_lock(Handle file) {
        return ::flock(handle_to_fd(file), LOCK_EX | LOCK_NB) == 0;
    }
    void directory_sync_parent(String8 path) {
        U64 end = path.length;
        while (end > 0 && path.data[end - 1] != '/') {
            end--;
        }
        // "a/b" → "a", "/b" → "/", "b" → "."
        AutoString8 dir{"."};
        if (end > 0) {
            dir = AutoString8(String8{path.data, max(end - 1, U64(1))});
        }
        int fd = open(dir.c_str, O_RDONLY | O_DIRECTORY);
        check_io("directory open", result_of(min(fd, 0)), 0);
        check_io("directory sync", result_of(fsync(fd)), 0);
        close(fd);
    }
    bool file_exists(String8 path) {
        struct stat st;
        int         err = stat(path.c_str(), &st);
        return err == 0;
    }
    void file_resize_zero(Handle file, U64 new_byte_count) {
        check_io("file resize", try_resize_zero(file, new_byte_count), 0);
    }
    bool file_try_disable_cow(Handle file) {
        int fd    = handle_to_fd(file);
        int flags = 0;
        if (ioctl(fd, FS_IOC_GETFLAGS, &flags) != 0) {
            return false;
        }
        flags |= FS_NOCOW_FL;
        return ioctl(fd, FS_IOC_SETFLAGS, &flags) == 0;
    }
    U64 file_get_offset(Handle file) {
        int fd = handle_to_fd(file);
        return static_cast<U64>(lseek(fd, 0, SEEK_CUR));
    }
    FileStats file_get_stats(Handle file) {
#if CORE_ENABLE_SHIMS
        if (is_shimmed(file)) {
            return FileStats{.byte_count = shims_of(file).file_size(file)};
        }
#endif
        int fd = handle_to_fd(file);

        struct stat stat;
        check_io("file stat", result_of(fstat(fd, &stat)), 0);
        return FileStats{
            .byte_count = static_cast<U64>(stat.st_size),
        };
    }

    // ========================================================================
    // process
    // ========================================================================
    static_assert(sizeof(pid_t) == sizeof(U32));
    static Handle linux_pid_to_handle(pid_t pid) {
        return Handle{.u32 = {memory_cast<U32>(&pid)}};
    }
    static pid_t linux_handle_to_pid(Handle handle) {
        return memory_cast<S32>(&handle.u32[0]);
    }

    Optional<Handle> process_fork() {
        pid_t pid = ::fork();
        static_assert(sizeof(pid_t) < sizeof(U64), "zero handle sentinel is guaranteed to be out of range for pid");
        if (pid == -1) {
            return {};
        }
        if (pid == 0) {
            return {zero_handle()};
        }
        return {linux_pid_to_handle(pid)};
    }
    bool process_wait(Handle process_to_wait_on) {
        int status = 0;
        ::waitpid(linux_handle_to_pid(process_to_wait_on), &status, 0);
        if (WIFEXITED(status)) {
            return true;
        }
        if (WIFSIGNALED(status)) {
            return true;
        }
        return false;
    }
    Handle process_get_handle() {
        return linux_pid_to_handle(::getpid());
    }
    void process_exit(int code) {
        ::_exit(code);
    }
    void process_exit_after(U32 seconds) {
        // @note SIGALRM's default action terminates the process
        ::alarm(seconds);
    }
    void process_pause() {
        ::pause();
    }

    // ========================================================================
    // streams
    // ========================================================================
    Handle stdin_stream() {
        return fd_to_handle(STDIN_FILENO);
    }

    Handle stdout_stream() {
        return fd_to_handle(STDOUT_FILENO);
    }

    Handle stderr_stream() {
        return fd_to_handle(STDERR_FILENO);
    }

    Pair<Handle, Handle> stream_pipe() {
        int fds[2];
        if (::pipe(fds) != 0) {
            return {zero_handle(), zero_handle()};
        }
        return {fd_to_handle(fds[0]), fd_to_handle(fds[1])};
    }

    void stream_write(Handle h, const void* data, U64 length) {
        int fd      = handle_to_fd(h);
        U64 written = 0;
        while (written < length) {
            ssize_t n = write(fd, static_cast<const char*>(data) + written, length - written);
            if (n <= 0) {
                break;
            }
            written += static_cast<U64>(n);
        }
    }

    void stream_write(Handle h, String8 s) {
        stream_write(h, s.data, s.length);
    }

    U64 stream_read(Handle h, void* out, U64 max_length) {
        int     fd = handle_to_fd(h);
        ssize_t n  = read(fd, out, max_length);
        if (n <= 0) {
            return 0;
        }
        return static_cast<U64>(n);
    }

    void stream_close(Handle h) {
        int fd = handle_to_fd(h);
        close(fd);
    }

    void random_bytes(U8* buf, U64 count) {
#if CORE_ENABLE_SHIMS
        if (Shims* shims = current_shims()) {
            shims->random_bytes(buf, count);
            return;
        }
#endif
        while (count > 0) {
            ssize_t n = getrandom(buf, count, 0);
            if (n <= 0) {
                continue;
            }
            buf += n;
            count -= static_cast<U64>(n);
        }
    }

#else
#error "OS library not implemented."
#endif

}
