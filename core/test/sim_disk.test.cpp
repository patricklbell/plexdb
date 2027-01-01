module;

module plexdb.test.sim_disk;

import plexdb.base;
import plexdb.os;
import plexdb.dynamic.containers;
import plexdb.test.random;
import xxhash;

using namespace plexdb;

bool overlaps(const SimOp& a, const SimOp& b) {
    return a.file == b.file && a.range.start < b.range.end && b.range.start < a.range.end;
}

static void resize_zero(DynamicArray<U8>& bytes, U64 length) {
    U64 old_length = bytes.length;
    resize(bytes, length);
    if (length > old_length) {
        os::memory_zero(bytes.ptr + old_length, length - old_length);
    }
}

static void apply(DynamicArray<U8>& bytes, U64 offset, const U8* data, U64 length) {
    if (length == 0) {
        return;
    }
    resize_zero(bytes, max(bytes.length, offset + length));
    os::memory_copy(bytes.ptr + offset, data, length);
}

static void apply(DynamicArray<U8>& bytes, const SimOp& op) {
    if (op.kind == SimOpKind::Resize) {
        resize_zero(bytes, op.range.end);
    } else {
        apply(bytes, op.range.start, op.bytes.ptr, op.bytes.length);
    }
}

os::Handle sim_file(SimDisk& disk, const char* name) {
    push_back(disk.files, SimFile{.name = name, .current = {}, .durable = {}});
    return sim_handle(disk.files.length - 1);
}

// @invariant never an open descriptor, so a system call that is not simulated fails
static constexpr U64 FIRST_HANDLE = 1_u64 << 30;

os::Handle sim_handle(U64 file) {
    return os::Handle{.u64 = {FIRST_HANDLE + file}};
}

U64 file_of(os::Handle handle) {
    assert_true_always(handle.u64[0] >= FIRST_HANDLE, "not a simulated file");
    return handle.u64[0] - FIRST_HANDLE;
}

void issue(SimDisk& disk, const SimOp& op) {
    disk.op_count = max(disk.op_count, op.id + 1);
    switch (op.kind) {
        case SimOpKind::Read:
        case SimOpKind::Delay:
            break;
        case SimOpKind::Write:
            push_back(disk.unsynced, SimWrite{.op = op, .completed = false});
            break;
        case SimOpKind::Resize:
            for (const SimWrite& w : disk.unsynced) {
                assert_true_always(w.completed || w.op.file != op.file, "a file is resized while a write to it is in flight");
            }
            push_back(disk.unsynced, SimWrite{.op = op, .completed = false});
            break;
        case SimOpKind::Sync: {
            SimSync sync{.id = op.id, .file = op.file, .covers = {}};
            for (const SimWrite& w : disk.unsynced) {
                if (w.completed && w.op.file == op.file) {
                    push_back(sync.covers, w.op.id);
                }
            }
            push_back(disk.syncs, move(sync));
            break;
        }
    }
}

static bool contains(const DynamicArray<U64>& ids, U64 id) {
    for (U64 other : ids) {
        if (other == id) {
            return true;
        }
    }
    return false;
}

static SimSync take_sync(SimDisk& disk, U64 id) {
    for (U64 i = 0; i < disk.syncs.length; i++) {
        if (disk.syncs[i].id == id) {
            SimSync sync  = move(disk.syncs[i]);
            disk.syncs[i] = move(disk.syncs[disk.syncs.length - 1]);
            pop_back(disk.syncs);
            return sync;
        }
    }
    assert_true_always(false, "no such sync is in flight");
    return {};
}

// completes `sync`; `reaches_disk` picks the writes that become durable
static void settle(SimDisk& disk, const SimSync& sync, auto&& reaches_disk) {
    DynamicArray<SimWrite> kept;
    U64                    n = 0;
    for (SimWrite& w : disk.unsynced) {
        if (!contains(sync.covers, w.op.id)) {
            push_back(kept, move(w));
        } else if (reaches_disk(n++)) {
            apply(disk.files[sync.file].durable, w.op);
        }
    }
    disk.unsynced = move(kept);
}

void complete(SimDisk& disk, const SimOp& op) {
    switch (op.kind) {
        case SimOpKind::Read:
        case SimOpKind::Delay:
            break;
        case SimOpKind::Write:
        case SimOpKind::Resize:
            apply(disk.files[op.file].current, op);
            for (SimWrite& w : disk.unsynced) {
                w.completed |= w.op.id == op.id;
            }
            break;
        case SimOpKind::Sync:
            settle(disk, take_sync(disk, op.id), [](U64) { return true; });
            break;
    }
}

U64 hash_of(const SimDisk& disk) {
    XXHash64 x{0};
    auto     add = [&](U64 value) {
        x.add(&value, sizeof(value));
    };
    for (const SimFile& f : disk.files) {
        add(f.current.length);
        x.add(f.current.ptr, f.current.length);
        add(f.durable.length);
        x.add(f.durable.ptr, f.durable.length);
    }
    for (const SimWrite& w : disk.unsynced) {
        add(U64(w.op.kind));
        add(w.op.file);
        add(w.op.range.start);
        add(w.op.range.end);
        add(U64(w.completed));
        x.add(w.op.bytes.ptr, w.op.bytes.length);
    }
    add(disk.syncs.length);
    return x.hash();
}

// ============================================================================
// power loss
// ============================================================================
// after none, all, and each prefix of the writes
enum PowerLoss : U64 {
    OnlyThis,
    AllButThis,
    FirstHalf,  // first half of its sectors, and all others
    SecondHalf, // second half of its sectors, and all others
    Garbage,    // and all others
    POWER_LOSS_COUNT,
};

static U64 power_loss_count(const SimDisk& disk) {
    return disk.unsynced.length == 0 ? 1 : 2 + disk.unsynced.length * POWER_LOSS_COUNT;
}

// durable contents only
static SimDisk powered_off(const SimDisk& disk) {
    SimDisk left;
    left.op_count = disk.op_count;
    for (const SimFile& f : disk.files) {
        push_back(left.files, SimFile{.name = f.name, .current = {}, .durable = f.durable});
    }
    return left;
}

static SimDisk powered_on(SimDisk left) {
    for (SimFile& f : left.files) {
        f.current = f.durable;
    }
    return left;
}

static U64 middle_sector(const SimOp& op) {
    return min((op.bytes.length / SIM_SECTOR_BYTES + 1) / 2 * SIM_SECTOR_BYTES, op.bytes.length);
}

static void apply_damaged(DynamicArray<U8>& bytes, const SimOp& op, PowerLoss fate) {
    if (op.kind == SimOpKind::Resize) {
        return;
    }
    U64 middle = middle_sector(op);
    if (fate == FirstHalf) {
        apply(bytes, op.range.start, op.bytes.ptr, middle);
    } else if (fate == SecondHalf) {
        apply(bytes, op.range.start + middle, op.bytes.ptr + middle, op.bytes.length - middle);
    } else if (fate == Garbage) {
        DynamicArray<U8> garbage;
        resize(garbage, op.bytes.length);
        os::memory_set(garbage.ptr, 0xA5, garbage.length);
        apply(bytes, op.range.start, garbage.ptr, garbage.length);
    }
}

static SimDisk after_power_loss(const SimDisk& before, U64 outcome) {
    SimDisk left = powered_off(before);
    bool    all  = outcome == 1;
    U64     n    = outcome < 2 ? MAX_U64 : (outcome - 2) / POWER_LOSS_COUNT;
    auto    fate = PowerLoss(outcome < 2 ? 0 : (outcome - 2) % POWER_LOSS_COUNT);
    for (U64 i = 0; i < before.unsynced.length; i++) {
        const SimOp&      op    = before.unsynced[i].op;
        DynamicArray<U8>& bytes = left.files[op.file].durable;
        bool              whole = all;
        if (n != MAX_U64) {
            whole = i == n ? fate == OnlyThis : fate != OnlyThis;
        }
        if (whole) {
            apply(bytes, op);
        } else if (i == n) {
            apply_damaged(bytes, op, fate);
        }
    }
    return powered_on(move(left));
}

SimDisk after_random_power_loss(const SimDisk& before, SimRng& rng) {
    SimDisk left = powered_off(before);
    for (const SimWrite& w : before.unsynced) {
        const SimOp&      op    = w.op;
        DynamicArray<U8>& bytes = left.files[op.file].durable;
        U64               fate  = below(rng, 3);
        if (fate == 0) {
            apply(bytes, op);
            continue;
        }
        if (fate == 1 || op.kind == SimOpKind::Resize) {
            continue;
        }
        for (U64 at = 0; at < op.bytes.length; at += SIM_SECTOR_BYTES) {
            U64 length = min(SIM_SECTOR_BYTES, op.bytes.length - at);
            U64 sector = below(rng, 5);
            if (sector < 2) {
                apply(bytes, op.range.start + at, op.bytes.ptr + at, length);
            } else if (sector == 2) {
                U8 garbage[SIM_SECTOR_BYTES];
                for (U8& byte : garbage) {
                    byte = U8(next(rng) >> 32);
                }
                apply(bytes, op.range.start + at, garbage, length);
            }
        }
    }
    return powered_on(move(left));
}

// ============================================================================
// the process ending
// ============================================================================
static U64 in_flight_writes(const SimDisk& disk) {
    U64 count = 0;
    for (const SimWrite& w : disk.unsynced) {
        count += U64(!w.completed);
    }
    return count;
}

// none, all, or a prefix of the writes in flight; resizes are all or nothing
static U64 process_end_count(const SimDisk& disk) {
    U64 in_flight = in_flight_writes(disk);
    return in_flight == 0 ? 1 : 2 + in_flight;
}

static SimDisk after_process_end(const SimDisk& before, U64 outcome) {
    SimDisk                left = before;
    DynamicArray<SimWrite> kept;
    U64                    n = 0;
    clear(left.syncs);
    for (SimWrite& w : left.unsynced) {
        if (!w.completed) {
            bool partly = outcome == 2 + n++;
            if (!partly && outcome != 1) {
                continue;
            }
            if (partly && w.op.kind == SimOpKind::Write) {
                resize(w.op.bytes, max(w.op.bytes.length / 2, 1_u64));
                w.op.range.end = w.op.range.start + w.op.bytes.length;
            }
            w.completed = true;
            apply(left.files[w.op.file].current, w.op);
        }
        push_back(kept, move(w));
    }
    left.unsynced = move(kept);
    return left;
}

// ============================================================================
// an operation failing
// ============================================================================
static const SimSync& sync_of(const SimDisk& disk, U64 id) {
    for (const SimSync& sync : disk.syncs) {
        if (sync.id == id) {
            return sync;
        }
    }
    assert_true_always(false, "no such sync is in flight");
    return disk.syncs[0];
}

static U64 failed_op_count(const SimDisk& before, const SimOp* completing) {
    if (!completing) {
        return 0;
    }
    switch (completing->kind) {
        // leave nothing that the process ending does not
        case SimOpKind::Read:
        case SimOpKind::Write:
        case SimOpKind::Resize:
        case SimOpKind::Delay:
            return 0;
        case SimOpKind::Sync:
            return 1 + sync_of(before, completing->id).covers.length;
    }
    return 0;
}

// the sync persisted none of its writes, or all but one
static SimDisk after_failed_sync(const SimDisk& before, const SimOp& op, U64 outcome) {
    SimDisk left = before;
    settle(left, take_sync(left, op.id), [&](U64 n) { return outcome > 0 && n != outcome - 1; });
    return after_process_end(left, 0);
}

// ============================================================================
// every failure
// ============================================================================
U64 failure_count(const SimDisk& before, const SimOp* completing) {
    return power_loss_count(before) + process_end_count(before) + failed_op_count(before, completing);
}

SimFailure nth_failure(const SimDisk& before, [[maybe_unused]] const SimOp* completing, U64 n) {
    assert_true(n < failure_count(before, completing), "no such failure");
    U64 losses = power_loss_count(before);
    U64 ends   = process_end_count(before);
    if (n < losses) {
        return {.kind = SimFailureKind::PowerLoss, .outcome = n};
    }
    if (n < losses + ends) {
        return {.kind = SimFailureKind::ProcessEnd, .outcome = n - losses};
    }
    return {.kind = SimFailureKind::FailedOp, .outcome = n - losses - ends};
}

SimDisk after_failure(const SimDisk& before, const SimOp* completing, SimFailure failure) {
    switch (failure.kind) {
        case SimFailureKind::PowerLoss:
            return after_power_loss(before, failure.outcome);
        case SimFailureKind::ProcessEnd:
            return after_process_end(before, failure.outcome);
        case SimFailureKind::FailedOp:
            break;
    }
    return after_failed_sync(before, *completing, failure.outcome);
}

// ============================================================================
// text
// ============================================================================
AutoString8 describe(const SimDisk& disk, const SimOp& op) {
    const char* name = op.kind == SimOpKind::Delay ? "" : disk.files[op.file].name;
    switch (op.kind) {
        case SimOpKind::Read:
            return fmt("#%llu read  %s [%llu, %llu)", op.id, name, op.range.start, op.range.end);
        case SimOpKind::Write:
            return fmt("#%llu write %s [%llu, %llu)", op.id, name, op.range.start, op.range.end);
        case SimOpKind::Resize:
            return fmt("#%llu resize %s to %llu", op.id, name, op.range.end);
        case SimOpKind::Sync:
            return fmt("#%llu sync  %s", op.id, name);
        case SimOpKind::Delay:
            return fmt("#%llu delay %llu us", op.id, op.range.end);
    }
    return {};
}

static AutoString8 describe_power_loss(const SimDisk& before, U64 outcome) {
    if (before.unsynced.length == 0) {
        return "power lost with nothing unsynced"_as;
    }
    if (outcome < 2) {
        return outcome == 0 ? "power lost, no unsynced write kept"_as : "power lost, every unsynced write kept"_as;
    }
    const char* fates[POWER_LOSS_COUNT] = {
        "keeping only",
        "keeping every unsynced write but",
        "keeping every unsynced write, but only the first half of",
        "keeping every unsynced write, but only the second half of",
        "keeping every unsynced write, with garbage in place of",
    };
    AutoString8 op = describe(before, before.unsynced[(outcome - 2) / POWER_LOSS_COUNT].op);
    return fmt("power lost, %s %s", fates[(outcome - 2) % POWER_LOSS_COUNT], op.c_str);
}

AutoString8 describe(const SimDisk& before, SimFailure failure) {
    U64 outcome = failure.outcome;
    switch (failure.kind) {
        case SimFailureKind::PowerLoss:
            return describe_power_loss(before, outcome);
        case SimFailureKind::ProcessEnd:
            if (outcome < 2) {
                return outcome == 0 ? "process ended, no write in flight done"_as : "process ended, every write in flight done"_as;
            }
            return fmt("process ended, the start of write %llu in flight done", outcome - 2);
        case SimFailureKind::FailedOp:
            break;
    }
    if (outcome == 0) {
        return "sync failed, nothing it covers written"_as;
    }
    return fmt("sync failed, all it covers written but write %llu", outcome - 1);
}
