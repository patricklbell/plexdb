export module plexdb.debug;

import plexdb.base;
import plexdb.os.core;

export namespace plexdb::debug {
    inline constexpr U64 k_async_frame_callers = 4;

    // call stack of the coroutines running on a thread maintained by coroutines
    struct AsyncFrame {
        const char* function = nullptr;
        const char* file     = nullptr;
        U64         line     = 0;
        AsyncFrame* parent   = nullptr;
        // return addresses at creation, symbolized only when the frame is printed
        U64 callers[k_async_frame_callers] = {};
    };
    inline thread_local AsyncFrame* g_async_frame = nullptr;

    // @note intentionally unbuffered so crash handlers can use it.
    template<typename... Args>
    void write_stderr(const char* fmt, Args... args) {
        char buf[512];
        auto flush = [](TArrayView<char>& b, U64 length) {
            os::stream_write(os::stderr_stream(), b.ptr, length);
        };
        BufferedString8 out{
            TArrayView<char>{buf, sizeof(buf)},
            flush
        };
        append_fmt(out, fmt, args...);
    }

    // @note unbuffered and safe inside handlers, but symbolizing allocates and takes a process-wide
    // lock, so a crash inside the allocator or inside symbolization can deadlock here.
    void write_stack_stderr(U64 skip_frames = 0);
    void write_async_stack_stderr();

    // @note unwinds only; cheap enough for every coroutine creation and safe from any thread.
    void capture_callers(AsyncFrame& frame);

    // The explicit function if set, else the first captured caller outside plexdb::coroutine.
    AutoString8 frame_function(const AsyncFrame& frame);
}
