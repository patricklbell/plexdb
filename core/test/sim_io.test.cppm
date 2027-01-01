module;
#include <coroutine>

export module plexdb.test.sim_io;

import plexdb.base;
import plexdb.os;
import plexdb.os.shims;
import plexdb.aio;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.test.random;
import plexdb.test.sim_disk;

using namespace plexdb;

// file I/O on a simulated disk in simulated time
export {
    struct SimEvent {
        U64  op        = 0; // index into SimHistory::ops
        bool completes = false;
        S64  at_us     = 0;
    };

    struct SimHistory {
        DynamicArray<SimOp>    ops;
        DynamicArray<SimEvent> events;
    };

    // microseconds, inclusive
    struct SimLatency {
        Rng1U64 access = {};
        Rng1U64 sync   = {};
    };

    using SimOpFilter  = AutoFunctor<bool(const SimOp&)>;
    using SimOpResults = AutoFunctor<os::FileResult(const SimOp&)>;

    // what an operation that did all it was asked returns
    os::FileResult complete_result(const SimOp& op);

    struct SimParked {
        U64         op     = 0; // index into SimHistory::ops
        bool        held   = false;
        S64         due_us = 0;
        void*       out    = nullptr; // read buffer
        const void* in     = nullptr; // write data
        bool        raced  = false;   // overlapped by a write

        coroutine::WaitQueue* done = nullptr; // woken once complete
    };

    // without latency, operations complete when issued unless held; with it, sim_run completes them
    // @note a read racing with a write returns garbage, racing writes assert
    // @note several may use one disk, one at a time
    struct SimIo {
        SimDisk*    disk = nullptr;
        SimLatency  latency{};
        SimRng      rng{};     // latencies
        SimRng      entropy{}; // os::random_bytes
        S64         now_us = 0;
        SimOpFilter holds{}; // held until sim_finish or sim_release
        // @note the disk keeps an operation that fails as in flight, for the process must stop
        SimOpResults            results{};
        DynamicArray<SimParked> parked{}; // in issue order
        SimHistory              history{};
        bool                    forgets = false;   // drops history when idle
        U64                     wake_op = MAX_U64; // latest wake_after
    };

    // this thread's clocks, sleeps, random bytes and file metadata come from `io`
    struct SimShims {
        os::Shims shims;

        explicit SimShims(SimIo* io);
    };

    // @note `io` and its disk must outlive the context
    aio::FileIOContext sim_io_context(SimIo * io);

    // owns its disk
    struct SimStorage {
        SimDisk            disk;
        SimIo              io{.disk = &disk};
        aio::FileIOContext ctx = sim_io_context(&io);
        SimShims           shims{&io};

        SimStorage()                             = default;
        SimStorage(const SimStorage&)            = delete;
        SimStorage& operator=(const SimStorage&) = delete;
    };

    // completes the next operation due; false if none can
    bool sim_step(SimIo & io);

    template<typename T>
    T sim_run(SimIo & io, coroutine::Task<T> task) {
        return coroutine::run(move(task), [&io]() { return sim_step(io); });
    }

    coroutine::Task<> sim_delay(SimIo * io, U64 microseconds);

    // completes the nth operation in flight
    void sim_finish(SimIo & io, U64 nth = 0);
    // completes all and stops holding
    void sim_release(SimIo & io);

    SimOpFilter sim_ops(SimOpKind kind);
    SimOpFilter sim_ops(SimOpKind kind, os::Handle file);

    U64 count_issued(const SimIo& io, const SimOpFilter& matches);
    U64 count_in_flight(const SimIo& io, const SimOpFilter& matches);

    // ========================================================================
    // history
    // ========================================================================
    void replay(SimDisk & disk, const SimHistory& history, const SimEvent& event);

    // `lines` events before `at`, and a few after
    AutoString8 trace(const SimDisk& disk, const SimHistory& history, U64 at, U64 lines = 40);
}
