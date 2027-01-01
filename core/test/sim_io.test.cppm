module;
#include <coroutine>

export module plexdb.test.sim_io;

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.test.random;
import plexdb.test.sim_disk;

using namespace plexdb;

// File I/O on a simulated disk, in simulated time. See core/test/README.md for which kind of test
// to write with it.
export {
    struct SimEvent {
        U64  op        = 0; // into SimHistory::ops
        bool completes = false;
        S64  at_us     = 0;
    };

    struct SimHistory {
        DynamicArray<SimOp>    ops;
        DynamicArray<SimEvent> events;
    };

    // microseconds, either end included
    struct SimLatency {
        Rng1U64 access = {};
        Rng1U64 sync   = {};
    };

    using SimOpFilter = AutoFunctor<bool(const SimOp&)>;

    struct SimParked {
        U64              op     = 0; // into SimHistory::ops
        bool             held   = false;
        S64              due_us = 0;
        void*            out    = nullptr; // of a read
        const void*      in     = nullptr; // of a write
        bool             raced  = false;   // a read that a write to the same bytes overlapped
        coroutine::Waker waker{};
    };

    // Without latency, an operation that is not held completes as it is issued. With it, each stays
    // in flight for a random time and needs sim_run, which moves time on to the next completion.
    // A read overlapped by a write to the same bytes returns garbage, as nothing says which it sees.
    // Two such writes are an error.
    // @note several may drive one disk, one after the other
    struct SimIo {
        SimDisk*                disk = nullptr;
        SimLatency              latency{};
        SimRng                  rng{};
        S64                     now_us = 0;
        SimOpFilter             holds{};  // stays in flight until sim_finish or sim_release
        DynamicArray<SimParked> parked{}; // in the order they were issued
        SimHistory              history{};
        bool                    forgets = false; // drops its history when idle, for runs too long to trace
    };

    // @note `io` and its disk must outlive the context
    aio::FileIOContext sim_io_context(SimIo * io);

    // a disk of its own, with the context to open files on it
    struct SimStorage {
        SimDisk            disk;
        SimIo              io{.disk = &disk};
        aio::FileIOContext ctx = sim_io_context(&io);

        SimStorage()                             = default;
        SimStorage(const SimStorage&)            = delete;
        SimStorage& operator=(const SimStorage&) = delete;
    };

    // completes the operation due next; false if none is in flight or all are held
    bool sim_step(SimIo & io);

    template<typename T>
    T sim_run(SimIo & io, coroutine::Task<T> task) {
        return coroutine::run(move(task), [&io]() { return sim_step(io); });
    }

    coroutine::Task<> sim_delay(SimIo * io, U64 microseconds);

    // completes the nth operation in flight
    void sim_finish(SimIo & io, U64 nth = 0);
    // completes every operation in flight, and holds no more
    void sim_release(SimIo & io);

    SimOpFilter sim_ops(SimOpKind kind);
    SimOpFilter sim_ops(SimOpKind kind, os::Handle file);

    U64 count_issued(const SimIo& io, const SimOpFilter& matches);
    U64 count_in_flight(const SimIo& io, const SimOpFilter& matches);

    // ========================================================================
    // history
    // ========================================================================
    void replay(SimDisk & disk, const SimHistory& history, const SimEvent& event);

    // the `lines` events before event `at`, and a few after it
    AutoString8 trace(const SimDisk& disk, const SimHistory& history, U64 at, U64 lines = 40);
}
