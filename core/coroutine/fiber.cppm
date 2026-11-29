module;
#include <coroutine>

#include <plexdb/macros/macros.h>
#include <plexdb/support/tracy/tracy.hpp>

export module plexdb.coroutine.fiber;

import plexdb.base;

// ============================================================================
// Tracy fibers for coroutines
//
// Tracy ends a zone by popping the zone stack of whichever fiber is current on the thread,
// so a zone that spans a suspension must end with the fiber it began in current, and zones
// within a fiber must nest. Otherwise the capture stops with "Zone is ended twice." or
// "Invalid order of zone begin and end events.".
//
// Each strand gets its own fiber. A strand is a root coroutine (Task::resume(),
// Start::Eager, a when_all runner) plus the lazy tasks it co_awaits: those run only while
// their parent is parked, so their zones nest in the parent's fiber.
//
// Rules for an awaiter (Task, Awaitable and the when_all runner follow them; build new
// awaiters from coroutine::Awaitable rather than by hand):
//   - await_suspend calls suspend_to_resumer() before anything that may resume another
//     coroutine, or suspend_by_transfer() when it returns a handle to resume
//   - await_resume calls enter(), or enter_if_transferred() if await_ready may have been true
//   - a suspended frame is destroyed through destroy_frame()
// ============================================================================
export namespace plexdb::coroutine::fiber {
    inline constexpr bool enabled =
#ifdef PLEXDB_ENABLE_TRACY_PROFILER
        true;
#else
        false;
#endif

    // Tracy keys fibers by name *pointer*, so a name must stay valid while its
    // fiber is in use: names live in the owning coroutine frame.
    struct FrameState {
        // "0x" + hex digits for pointer + NUL
        static constexpr int k_len      = 2 + static_cast<int>(sizeof(void*)) * 2 + 1;
        char                 own[k_len] = {};
        // fiber this frame's body executes in: `own` for roots/runners/eager
        // tasks, the awaiting parent's fiber for co_awaited lazy tasks
        const char* runs_in = nullptr;
        // fiber of the coroutine co_awaiting this one (Task only)
        const char* return_to = nullptr;
    };
    struct EmptyFrameState {};
    using FrameStateT = Conditional<enabled, FrameState, EmptyFrameState>;

    struct Saved {
        const char* fiber = nullptr;
    };
    struct EmptySaved {};
    using SavedT = Conditional<enabled, Saved, EmptySaved>;

    // Context Tracy currently considers active on this thread (nullptr = the
    // thread itself). Must only be changed through switch_to().
    inline thread_local const char* g_current = nullptr;

    // Context to restore whenever the innermost h.resume() returns to its caller.
    inline constexpr U32            k_max_resume_depth = 256;
    inline thread_local const char* g_resumer_stack[k_max_resume_depth]{};
    inline thread_local U32         g_resumer_depth = 0;

    // Set by a symmetric-transfer await_suspend and consumed by the target's
    // await_resume, which runs immediately afterwards on the same thread.
    inline thread_local bool g_transfer_pending = false;

    inline void switch_to(const char* f) noexcept {
        if constexpr (enabled) {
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
    }

    // A coroutine body is about to run (again) in fiber `f`.
    inline void enter(const char* f) noexcept {
        if constexpr (enabled) {
            if (g_transfer_pending) {
                g_transfer_pending = false;
            } else {
                assert_true(g_resumer_depth < k_max_resume_depth, "tracy fiber: nested coroutine resumption too deep");
                g_resumer_stack[g_resumer_depth++] = g_current;
            }
            switch_to(f);
        }
    }

    // A coroutine body suspends and control returns to whoever resumed it.
    inline void suspend_to_resumer() noexcept {
        if constexpr (enabled) {
            assert_true(g_resumer_depth > 0, "tracy fiber: coroutine suspended without a matching enter()");
            switch_to(g_resumer_stack[--g_resumer_depth]);
        }
    }

    // A coroutine body suspends by returning another coroutine's handle from
    // await_suspend. The target must be resumed in one of this module's
    // awaiters, whose await_resume calls enter().
    inline void suspend_by_transfer() noexcept {
        if constexpr (enabled) {
            g_transfer_pending = true;
        }
    }

    // Re-entry for an awaiter that may not have suspended at all (await_ready
    // returned true): only a pending transfer means the body actually left.
    inline void enter_if_transferred(const char* f) noexcept {
        if constexpr (enabled) {
            if (g_transfer_pending) {
                enter(f);
            }
        }
    }

    inline void name_frame(FrameState& s, const void* frame) noexcept {
        constexpr char k_hex[] = "0123456789abcdef";
        auto           v       = reinterpret_cast<uintptr_t>(frame);
        constexpr int  n       = static_cast<int>(sizeof(void*)) * 2;
        s.own[0]               = '0';
        s.own[1]               = 'x';
        for (int i = n - 1; i >= 0; --i) {
            s.own[2 + i] = k_hex[v & 0xf];
            v >>= 4;
        }
        s.own[2 + n] = '\0';
    }
    inline void name_frame(EmptyFrameState&, const void*) noexcept {
    }

    // Root of a new strand: run in the frame's own fiber.
    inline void run_in_own(FrameState& s) noexcept {
        s.runs_in = s.own;
    }
    inline void run_in_own(EmptyFrameState&) noexcept {
    }

    // About to be co_awaited from the current context. `share` = run in the
    // awaiter's fiber (lazy child) rather than keep an own fiber (eager task).
    inline void awaited_from_current(FrameState& s, bool share) noexcept {
        s.return_to = g_current;
        if (share) {
            s.runs_in = g_current;
        }
    }
    inline void awaited_from_current(EmptyFrameState&, bool) noexcept {
    }

    inline const char* runs_in(const FrameState& s) noexcept {
        return s.runs_in;
    }
    inline const char* runs_in(const EmptyFrameState&) noexcept {
        return nullptr;
    }
    inline const char* return_to(const FrameState& s) noexcept {
        return s.return_to;
    }
    inline const char* return_to(const EmptyFrameState&) noexcept {
        return nullptr;
    }

    inline void save_current(Saved& s) noexcept {
        s.fiber = g_current;
    }
    inline void save_current(EmptySaved&) noexcept {
    }
    inline const char* saved(const Saved& s) noexcept {
        return s.fiber;
    }
    inline const char* saved(const EmptySaved&) noexcept {
        return nullptr;
    }

    // Destroying a frame that is still suspended runs the destructors of its
    // live locals, including open ScopedZones (and, recursively, those of any
    // child frames it owns). Those must end in the fiber they began in.
    template<typename Promise>
    void destroy_frame(std::coroutine_handle<Promise> h) noexcept {
        if constexpr (enabled) {
            // runs_in is null only for a lazy task that never started (no zones)
            const char* f = runs_in(h.promise().fiber_state);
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
}
