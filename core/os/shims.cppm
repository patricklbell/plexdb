export module plexdb.os.shims;

import plexdb.base;
import plexdb.os.function;
import plexdb.os.core;

// system calls a test replaces on its own thread
// @note only in builds with tests
export namespace plexdb::os {
    struct Shims {
        AutoFunctor<S64()>                       monotonic_us;
        AutoFunctor<S64(Handle, U64 byte_count)> file_resize; // 0 or a negated errno
        AutoFunctor<U64(Handle)>                 file_size;

        Shims(AutoFunctor<S64()> monotonic_us, AutoFunctor<S64(Handle, U64)> file_resize, AutoFunctor<U64(Handle)> file_size);
        Shims(const Shims&)            = delete;
        Shims& operator=(const Shims&) = delete;
        ~Shims();

        Shims* previous;
    };

    // innermost of this thread, or nullptr
    Shims* current_shims();
}
