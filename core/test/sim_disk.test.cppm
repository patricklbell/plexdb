export module plexdb.test.sim_disk;

import plexdb.base;
import plexdb.os;
import plexdb.dynamic.containers;
import plexdb.test.random;

using namespace plexdb;

// What files hold, and what is left of them after a failure. Nothing here runs or waits: an
// operation is a value that is issued, then completed.
export {
    inline constexpr U64 SIM_SECTOR_BYTES = 512;

    enum class SimOpKind : U8 {
        Read,
        Write,
        Sync,
        Resize,
        Delay,
    };

    struct SimOp {
        U64              id    = 0;
        SimOpKind        kind  = SimOpKind::Read;
        U64              file  = 0;
        Rng1U64          range = {}; // a resize ends at the new size, a delay lasts its length in microseconds
        DynamicArray<U8> bytes;      // of a write
    };

    bool overlaps(const SimOp& a, const SimOp& b);

    struct SimFile {
        const char*      name = "";
        DynamicArray<U8> current; // as reads find it
        DynamicArray<U8> durable; // as of the last sync
    };

    // a write or resize that no sync has covered
    struct SimWrite {
        SimOp op;
        bool  completed = false;
    };

    // @note only what had completed when a sync was issued is durable once it completes
    struct SimSync {
        U64               id   = 0;
        U64               file = 0;
        DynamicArray<U64> covers; // writes, by id
    };

    struct SimDisk {
        DynamicArray<SimFile>  files;
        DynamicArray<SimWrite> unsynced;     // in the order they were issued
        DynamicArray<SimSync>  syncs;        // in flight
        U64                    op_count = 0; // the next id: a write may outlive the process that issued it
    };

    // a new empty file. Its handle is its index, so it names the same file on copies of the disk
    os::Handle sim_file(SimDisk & disk, const char* name = "file");

    void issue(SimDisk & disk, const SimOp& op);
    void complete(SimDisk & disk, const SimOp& op);

    // equal for disks that every later operation and failure would treat alike
    U64 hash_of(const SimDisk& disk);

    // ========================================================================
    // failures
    //   Everything a new process could find had the old one ended here, numbered so that a loop
    //   covers it. `completing` is the operation about to complete, if any: it can also fail.
    // ========================================================================
    enum class SimFailureKind : U8 {
        PowerLoss,  // unsynced writes are kept, dropped, torn or replaced by garbage
        ProcessEnd, // power stays on: completed writes are kept, those in flight may not be
        FailedOp,   // which ends the process too. A failed sync leaves its writes only in the cache,
                    // where reads find them, and later syncs report success without writing them
    };

    struct SimFailure {
        SimFailureKind kind    = SimFailureKind::PowerLoss;
        U64            outcome = 0;
    };

    U64         failure_count(const SimDisk& before, const SimOp* completing);
    SimFailure  nth_failure(const SimDisk& before, const SimOp* completing, U64 n);
    SimDisk     after_failure(const SimDisk& before, const SimOp* completing, SimFailure failure);
    AutoString8 describe(const SimDisk& before, SimFailure failure);

    // a power loss that treats every sector of every unsynced write at random
    SimDisk after_random_power_loss(const SimDisk& before, SimRng& rng);

    AutoString8 describe(const SimDisk& disk, const SimOp& op);
}
