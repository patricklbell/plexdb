module;
#include <coroutine>

export module plexdb.test.sim_io;

import plexdb.base;
import plexdb.os;
import plexdb.aio;

using namespace plexdb;

export {
    struct SimRng {
        U64 state = 0x9E3779B97F4A7C15;
    };

    U64 next(SimRng & rng);
    U64 below(SimRng & rng, U64 n);

    inline constexpr U64 SIM_SECTOR_BYTES = 512;

    struct SimFile {
        DynamicArray<U8> current;
        DynamicArray<U8> durable; // as of the last sync
        DynamicArray<U8> crashed; // as left by the crash, once captured
    };

    // a write or resize not yet synced
    struct SimWrite {
        U64              file_idx = 0;
        U64              offset   = 0;
        DynamicArray<U8> bytes;
        Optional<U64>    resize; // the new size
    };

    // an op the disk was given: a write or resize, or a sync of the file
    struct SimOp {
        bool     is_sync = false;
        SimWrite write;
    };

    // thrown by the op a disk stops at
    struct SimStopped {};

    // An in-memory disk that loses unsynced writes on power loss. Its files are named by handles
    // from `sim_file` and only reachable through `sim_io_context`. Just before op `crash_at` (a
    // write, resize or sync) it captures what the disk could hold after a crash: the durable bytes
    // with each pending resize dropped or applied, and each pending write dropped, applied, or
    // applied to a random subset of its sectors with garbage in others. The process ends without
    // power loss at op `stop_at`: the next one sees what this one wrote, synced or not.
    struct SimDisk {
        DynamicArray<SimFile>  files;
        DynamicArray<SimWrite> pending;
        DynamicArray<SimOp>    history; // every op, when `records`
        bool                   records  = false;
        U64                    ops      = 0;
        U64                    crash_at = MAX_U64;
        U64                    stop_at  = MAX_U64;
        bool                   crashed  = false;
        SimRng                 rng;
    };

    // a new empty file
    os::Handle sim_file(SimDisk & disk);

    // a disk holding `crashed`'s crash image, its files under the same handles
    SimDisk sim_restart(const SimDisk& crashed);

    // a crash after every op so far, if none was captured
    void finish(SimDisk & disk);

    // ========================================================================
    // every failure at one op
    //   Replay a history op by op with `apply_op`; before each, the functions below give what a new
    //   process could find had the old one ended there. They are numbered, so a loop covers them all.
    // ========================================================================
    // also what the process finds if the old one simply ended, with power on
    SimDisk copy_files(const SimDisk& disk);
    void    apply_op(SimDisk & disk, const SimOp& op);

    // Power was lost: none or all of the pending writes reached the disk, or, for each write, it
    // alone did, all others did, or they did with it torn or replaced by garbage.
    U64     power_loss_count(const SimDisk& disk);
    SimDisk after_power_loss(const SimDisk& disk, U64 outcome);

    // `op` failed, which ends the process, and power stayed on.
    // - a write was applied up to its middle, or not at all
    // - a sync left some or all of what it should have written only in the cache, where reads find
    //   it, and later syncs report success without writing it
    U64     failed_op_count(const SimDisk& before, const SimOp& op);
    SimDisk after_failed_op(const SimDisk& before, const SimOp& op, U64 outcome);

    // @note the disk must outlive the context
    aio::FileIOContext sim_io_context(SimDisk * disk);
}
