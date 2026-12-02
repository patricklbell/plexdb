module;
#include <bit>
#include <stacktrace>
#include <type_traits>

module plexdb.debug;

import plexdb.os.core;
import plexdb.os.thread;

namespace plexdb::debug {
    using ULL = unsigned long long;

    static_assert(sizeof(std::stacktrace_entry) == sizeof(U64) && std::is_trivially_copyable_v<std::stacktrace_entry>);

    // @note libstdc++ symbolizes through libbacktrace state that is filled lazily without locking.
    static os::Handle symbolize_mutex() {
        static const os::Handle mutex = os::mutex_open();
        return mutex;
    }

    void write_stack_stderr(U64 skip_frames) {
        const auto       trace = std::stacktrace::current(skip_frames + 1);
        const os::Handle mutex = symbolize_mutex();
        os::mutex_lock(mutex);
        for (U64 i = 0; i < trace.size(); i++) {
            const std::string desc = trace[i].description();
            const std::string file = trace[i].source_file();
            write_stderr("  #%llu %s at %s:%u\n", ULL(i), desc.empty() ? "??" : desc.c_str(), file.empty() ? "??" : file.c_str(), trace[i].source_line());
        }
        os::mutex_unlock(mutex);
    }

    void write_async_stack_stderr() {
        if constexpr (!k_debug) {
            return;
        }
        write_stderr("async stack:\n");
        U64 depth = 0;
        for (const AsyncFrame* f = g_async_frame; f; f = f->parent, depth++) {
            const AutoString8 function = frame_function(*f);
            const char*       name     = function.length > 0 ? function.c_str : "<unnamed coroutine>";
            if (f->file) {
                write_stderr("  #%llu %s (%s:%llu)\n", ULL(depth), name, f->file, ULL(f->line));
            } else {
                write_stderr("  #%llu %s\n", ULL(depth), name);
            }
        }
        if (depth == 0) {
            write_stderr("  <empty>\n");
        }
    }

    void capture_callers(AsyncFrame& frame) {
        const auto trace = std::stacktrace::current(1, k_async_frame_callers);
        for (U64 i = 0; i < trace.size(); i++) {
            frame.callers[i] = std::bit_cast<U64>(trace[i]);
        }
    }

    AutoString8 frame_function(const AsyncFrame& frame) {
        if (frame.function) {
            return AutoString8{frame.function};
        }
        AutoString8      name;
        const os::Handle mutex = symbolize_mutex();
        os::mutex_lock(mutex);
        for (U64 pc : frame.callers) {
            if (pc == 0) {
                break;
            }
            const std::string desc = std::bit_cast<std::stacktrace_entry>(pc).description();
            const String8     candidate{desc.c_str(), desc.size()};
            if (candidate.length > 0 && !contains(candidate, String8{"plexdb::coroutine"})) {
                name = candidate;
                break;
            }
        }
        os::mutex_unlock(mutex);
        return name;
    }

}

// GDB:  call plexdb_async_stack()
// LLDB: expr plexdb_async_stack()
extern "C" [[gnu::used]] void plexdb_async_stack() {
    plexdb::debug::write_async_stack_stderr();
}
