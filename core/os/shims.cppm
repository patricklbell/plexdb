export module plexdb.os.shims;

import plexdb.base;
import plexdb.os.function;
import plexdb.os.core;

// what a test replaces in the os layer, on its own thread
// @note only in builds with tests
export namespace plexdb::os {
    // handles from here on are never open descriptors. A file call on one goes to its shim, or
    // stops the process if it has none
    inline constexpr U64 FIRST_SHIMMED_HANDLE = 1_u64 << 30;

    bool is_shimmed(Handle handle);

    using ClockShim      = AutoFunctor<S64()>; // nanoseconds
    using SleepShim      = AutoFunctor<void(U32 ms)>;
    using RandomShim     = AutoFunctor<void(U8* out, U64 count)>;
    using FileResizeShim = AutoFunctor<FileResult(Handle, U64 byte_count)>;
    using FileSizeShim   = AutoFunctor<U64(Handle)>;

    struct Shims {
        ClockShim      monotonic_ns;
        ClockShim      unix_ns;
        SleepShim      sleep_ms;
        RandomShim     random_bytes;
        FileResizeShim file_resize;
        FileSizeShim   file_size;
        Shims*         previous;

        // @note no defaults: a test that leaves one out does not compile
        Shims(ClockShim monotonic_ns, ClockShim unix_ns, SleepShim sleep_ms, RandomShim random_bytes, FileResizeShim file_resize, FileSizeShim file_size);
        Shims(const Shims&)            = delete;
        Shims& operator=(const Shims&) = delete;
        ~Shims();
    };

    // innermost of this thread, or nullptr
    Shims* current_shims();
    // @precondition `handle` is shimmed
    Shims& shims_of(Handle handle);
}
