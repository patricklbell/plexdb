module;
#include <coroutine>

#include <plexdb/macros/macros.h>
#include <plexdb/support/tracy/tracy.hpp>

export module plexdb.coroutine.fiber;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.os.core;

// ============================================================================
// Tracy fibers for coroutines
//
// Tracy keeps a stack of open zones per fiber and ends a zone by popping the stack of
// whichever fiber is current. A coroutine can stop halfway through a zone and continue
// later, after other coroutines have run on the same thread, so the fiber current when its
// code runs must be the one its zones were opened in. Otherwise the capture stops with
// "Zone is ended twice." or "Invalid order of zone begin and end events.".
//
// A coroutine started on its own (resume(), Start::Eager, a when_all runner) gets its own
// fiber. A coroutine that is co_awaited runs in its caller's fiber: the caller waits for it
// to finish, so their zones nest.
//
// Coroutine types report each step of a coroutine's life through the hooks exported below,
// one call per step. Build new suspension points from coroutine::Awaitable, which already
// does this.
// ============================================================================
namespace plexdb::coroutine::fiber {
    // nullptr is the thread itself
    inline thread_local const char* g_current = nullptr;

    // fibers to return to, one per nested resume() of a coroutine on this thread
    inline constexpr U32            k_max_resume_depth = 256;
    inline thread_local const char* g_resumer_stack[k_max_resume_depth]{};
    inline thread_local U32         g_resumer_depth = 0;

    // set when a coroutine hands control straight to another instead of returning to
    // its resumer: the other takes over the resumer and must not push it again
    inline thread_local bool g_transfer_pending = false;

    inline void switch_to(const char* f) noexcept {
        if (f == g_current) {
            return;
        }
        g_current = f;
        if (f) {
            TracyFiberEnter(f);
        } else {
            TracyFiberLeave;
        }
    }

    inline void enter(const char* f) noexcept {
        if (g_transfer_pending) {
            g_transfer_pending = false;
        } else {
            assert_true(g_resumer_depth < k_max_resume_depth, "tracy fiber: nested coroutine resumption too deep");
            g_resumer_stack[g_resumer_depth++] = g_current;
        }
        switch_to(f);
    }

    inline void leave_to_resumer() noexcept {
        assert_true(g_resumer_depth > 0, "tracy fiber: coroutine suspended without being entered");
        switch_to(g_resumer_stack[--g_resumer_depth]);
    }
}

export namespace plexdb::coroutine::fiber {
    inline constexpr bool enabled =
#ifdef PLEXDB_ENABLE_TRACY_PROFILER
        true;
#else
        false;
#endif

    struct FrameState {
        const char* own       = nullptr;
        const char* runs_in   = nullptr;
        const char* return_to = nullptr;
    };
    struct EmptyFrameState {};
    using FrameStateT = Conditional<enabled, FrameState, EmptyFrameState>;

    struct Parked {
        const char* fiber = nullptr;
    };
    struct EmptyParked {};
    using ParkedT = Conditional<enabled, Parked, EmptyParked>;

    // Tracy keys fibers by name pointer and reads the name lazily, possibly after the frame is
    // freed, so each frame address gets one name that is never freed. Allocators reuse
    // addresses, so the table stays bounded by the peak number of live frames.
    inline const char* name_for(const void* frame) noexcept {
        // "0x" + hex digits for pointer + NUL
        constexpr int                                     n     = static_cast<int>(sizeof(void*)) * 2;
        static thread_local DynamicMap<U64, const char*>* names = new DynamicMap<U64, const char*>{};
        U64                                               key   = reinterpret_cast<uintptr_t>(frame);
        if (const char** found = find(*names, key)) {
            return *found;
        }
        constexpr char k_hex[] = "0123456789abcdef";
        char*          name    = reinterpret_cast<char*>(os::allocate(2 + n + 1));
        U64            v       = key;
        name[0]                = '0';
        name[1]                = 'x';
        for (int i = n - 1; i >= 0; --i) {
            name[2 + i] = k_hex[v & 0xf];
            v >>= 4;
        }
        name[2 + n] = '\0';
        insert(*names, key, static_cast<const char*>(name));
        return name;
    }

    // The frame was just created. `own_fiber` for a coroutine that starts on its own.
    inline void created(FrameState& s, const void* frame, bool own_fiber) noexcept {
        s.own = name_for(frame);
        if (own_fiber) {
            s.runs_in = s.own;
        }
    }
    inline void created(EmptyFrameState&, const void*, bool) noexcept {
    }

    // The coroutine is started directly with resume() instead of being co_awaited.
    inline void started_as_root(FrameState& s) noexcept {
        s.runs_in = s.own;
    }
    inline void started_as_root(EmptyFrameState&) noexcept {
    }

    // The body begins running.
    inline void started(const FrameState& s) noexcept {
        enter(s.runs_in);
    }
    inline void started(const EmptyFrameState&) noexcept {
    }

    // The caller co_awaits the coroutine `s` and hands control to it. `shares_fiber` for
    // a coroutine that has not started yet, which then runs in the caller's fiber.
    inline void awaited(FrameState& s, bool shares_fiber) noexcept {
        s.return_to = g_current;
        if (shares_fiber) {
            s.runs_in = g_current;
        }
        g_transfer_pending = true;
    }
    inline void awaited(EmptyFrameState&, bool) noexcept {
    }

    // The caller continues after co_await of `s`, which may have finished without the
    // caller ever pausing.
    inline void await_returned(const FrameState& s) noexcept {
        if (g_transfer_pending) {
            enter(s.return_to);
        }
    }
    inline void await_returned(const EmptyFrameState&) noexcept {
    }

    // The body finished. Returns the coroutine to run next: `next`, or when null, control
    // goes back to whoever resumed the body.
    inline std::coroutine_handle<> finished(std::coroutine_handle<> next) noexcept {
        if (next) {
            if constexpr (enabled) {
                g_transfer_pending = true;
            }
            return next;
        }
        if constexpr (enabled) {
            leave_to_resumer();
        }
        return std::noop_coroutine();
    }

    // The body pauses until something outside calls resume() on it.
    inline void park(Parked& parked) noexcept {
        parked.fiber = g_current;
        leave_to_resumer();
    }
    inline void park(EmptyParked&) noexcept {
    }

    // The body continues after park().
    inline void unpark(const Parked& parked) noexcept {
        enter(parked.fiber);
    }
    inline void unpark(const EmptyParked&) noexcept {
    }

    // Destroying a paused frame ends its open zones, and those of the frames it owns, so
    // it is done in the fiber they began in.
    template<typename Promise>
    void destroy(std::coroutine_handle<Promise> h) noexcept {
        if constexpr (enabled) {
            // a coroutine that never started has no fiber and no zones
            const char* f = h.promise().fiber_state.runs_in;
            if (!h.done() && f) {
                const char* prev = g_current;
                switch_to(f);
                h.destroy();
                switch_to(prev);
                return;
            }
        }
        h.destroy();
    }

    inline const char* current() noexcept {
        return g_current;
    }

    // No coroutine is running on this thread.
    inline bool idle() noexcept {
        return g_current == nullptr && g_resumer_depth == 0 && !g_transfer_pending;
    }
}
