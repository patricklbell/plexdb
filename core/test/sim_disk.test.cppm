export module plexdb.test.sim_disk;

import plexdb.base;
import plexdb.os;
import plexdb.dynamic.containers;
import plexdb.test.random;

using namespace plexdb;

// file contents and what failures leave of them; operations are values, issued then completed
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
        Rng1U64          range = {}; // new size of a resize, microseconds of a delay
        DynamicArray<U8> bytes;      // write data
    };

    bool overlaps(const SimOp& a, const SimOp& b);

    struct SimFile {
        const char*      name = "";
        DynamicArray<U8> current; // as reads see it
        DynamicArray<U8> durable; // as of the last sync
    };

    // write or resize not yet synced
    struct SimWrite {
        SimOp op;
        bool  completed = false;
    };

    // @note covers only operations completed before it was issued
    struct SimSync {
        U64               id   = 0;
        U64               file = 0;
        DynamicArray<U64> covers; // write ids
    };

    struct SimDisk {
        DynamicArray<SimFile>  files;
        DynamicArray<SimWrite> unsynced;     // in issue order
        DynamicArray<SimSync>  syncs;        // in flight
        U64                    op_count = 0; // next id; never reused
    };

    // handles are valid on copies of the disk
    os::Handle sim_file(SimDisk & disk, const char* name = "file");
    // of the nth file
    os::Handle sim_handle(U64 file);
    U64        file_of(os::Handle handle);

    void issue(SimDisk & disk, const SimOp& op);
    void complete(SimDisk & disk, const SimOp& op);

    // equal under every later operation and failure
    U64 hash_of(const SimDisk& disk);

    // ========================================================================
    // failures
    //   every state a new process could find, numbered; `completing` can also fail
    // ========================================================================
    enum class SimFailureKind : U8 {
        PowerLoss,  // unsynced writes are kept, dropped, torn or garbage
        ProcessEnd, // completed writes are kept, those in flight may not be
        FailedOp,   // ends the process; after a failed sync, its writes stay cached and later syncs still succeed
    };

    struct SimFailure {
        SimFailureKind kind    = SimFailureKind::PowerLoss;
        U64            outcome = 0;
    };

    U64         failure_count(const SimDisk& before, const SimOp* completing);
    SimFailure  nth_failure(const SimDisk& before, const SimOp* completing, U64 n);
    SimDisk     after_failure(const SimDisk& before, const SimOp* completing, SimFailure failure);
    AutoString8 describe(const SimDisk& before, SimFailure failure);

    // power loss, each unsynced sector at random
    SimDisk after_random_power_loss(const SimDisk& before, SimRng& rng);

    AutoString8 describe(const SimDisk& disk, const SimOp& op);
}
