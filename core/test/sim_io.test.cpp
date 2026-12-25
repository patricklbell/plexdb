module;
#include <coroutine>

module plexdb.test.sim_io;

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.coroutine;

using namespace plexdb;

U64 next(SimRng& rng) {
    rng.state ^= rng.state << 13;
    rng.state ^= rng.state >> 7;
    rng.state ^= rng.state << 17;
    return rng.state;
}

U64 below(SimRng& rng, U64 n) {
    return next(rng) % n;
}

static SimFile& file_of(SimDisk& disk, os::Handle file) {
    assert_true(file.u64[0] < disk.files.length, "not a simulated file");
    return disk.files[file.u64[0]];
}

static void copy_bytes(DynamicArray<U8>& dst, const DynamicArray<U8>& src) {
    resize(dst, src.length);
    if (src.length > 0) {
        os::memory_copy(dst.ptr, src.ptr, src.length);
    }
}

static void resize_zero(DynamicArray<U8>& bytes, U64 length) {
    U64 old_length = bytes.length;
    resize(bytes, length);
    if (length > old_length) {
        os::memory_zero(bytes.ptr + old_length, length - old_length);
    }
}

static void apply(DynamicArray<U8>& bytes, U64 offset, const U8* data, U64 length) {
    resize_zero(bytes, max(bytes.length, offset + length));
    os::memory_copy(bytes.ptr + offset, data, length);
}

static void apply(DynamicArray<U8>& bytes, const SimWrite& w) {
    if (w.resize) {
        resize_zero(bytes, *w.resize);
    } else {
        apply(bytes, w.offset, w.bytes.ptr, w.bytes.length);
    }
}

static SimWrite copy_write(const SimWrite& w) {
    SimWrite copy{.file_idx = w.file_idx, .offset = w.offset, .bytes = {}, .resize = w.resize};
    copy_bytes(copy.bytes, w.bytes);
    return copy;
}

static void capture_crash(SimDisk& disk) {
    for (SimFile& f : disk.files) {
        copy_bytes(f.crashed, f.durable);
    }
    for (const SimWrite& w : disk.pending) {
        DynamicArray<U8>& image = disk.files[w.file_idx].crashed;
        if (w.resize) {
            if (below(disk.rng, 2) == 0) {
                resize_zero(image, *w.resize);
            }
            continue;
        }
        switch (below(disk.rng, 3)) {
            case 0:
                break;
            case 1:
                apply(image, w.offset, w.bytes.ptr, w.bytes.length);
                break;
            default:
                for (U64 at = 0; at < w.bytes.length; at += SIM_SECTOR_BYTES) {
                    U64 sector_bytes = min(SIM_SECTOR_BYTES, w.bytes.length - at);
                    U64 fate         = below(disk.rng, 5);
                    if (fate < 2) {
                        apply(image, w.offset + at, w.bytes.ptr + at, sector_bytes);
                    } else if (fate == 2) {
                        U8 garbage[SIM_SECTOR_BYTES];
                        for (U8& byte : garbage) {
                            byte = U8(next(disk.rng) >> 32);
                        }
                        apply(image, w.offset + at, garbage, sector_bytes);
                    }
                }
                break;
        }
    }
    disk.crashed = true;
}

static void before_op(SimDisk& disk) {
    if (!disk.crashed && disk.ops == disk.crash_at) {
        capture_crash(disk);
    }
    if (disk.ops >= disk.stop_at) {
        throw SimStopped{};
    }
}

os::Handle sim_file(SimDisk& disk) {
    push_back(disk.files, SimFile{});
    return os::Handle{.u64 = {disk.files.length - 1}};
}

SimDisk sim_restart(const SimDisk& crashed) {
    assert_true(crashed.crashed, "no crash was captured");
    SimDisk disk;
    for (const SimFile& f : crashed.files) {
        push_back(disk.files, SimFile{});
        SimFile& restarted = disk.files[disk.files.length - 1];
        copy_bytes(restarted.current, f.crashed);
        copy_bytes(restarted.durable, f.crashed);
    }
    return disk;
}

void finish(SimDisk& disk) {
    if (!disk.crashed) {
        capture_crash(disk);
    }
}

SimDisk copy_files(const SimDisk& disk) {
    SimDisk copy;
    for (const SimFile& f : disk.files) {
        push_back(copy.files, SimFile{});
        copy_bytes(copy.files[copy.files.length - 1].current, f.current);
        copy_bytes(copy.files[copy.files.length - 1].durable, f.durable);
    }
    for (const SimWrite& w : disk.pending) {
        push_back(copy.pending, copy_write(w));
    }
    return copy;
}

// removes the file's pending writes, applying those `reaches_disk` picks by their number
static void settle_pending(SimDisk& disk, U64 file_idx, auto&& reaches_disk) {
    DynamicArray<SimWrite> kept;
    U64                    n = 0;
    for (SimWrite& w : disk.pending) {
        if (w.file_idx != file_idx) {
            push_back(kept, move(w));
        } else if (reaches_disk(n++)) {
            apply(disk.files[file_idx].durable, w);
        }
    }
    disk.pending = move(kept);
}

void apply_op(SimDisk& disk, const SimOp& op) {
    U64 file_idx = op.write.file_idx;
    disk.ops++;
    if (op.is_sync) {
        settle_pending(disk, file_idx, [](U64) { return true; });
        return;
    }
    apply(disk.files[file_idx].current, op.write);
    push_back(disk.pending, copy_write(op.write));
}

// ============================================================================
// failures
// ============================================================================
enum PowerLoss : U64 {
    OnlyThis,
    AllButThis,
    FirstHalf,  // of its sectors, and all others
    SecondHalf, // of its sectors, and all others
    Garbage,    // and all others
    POWER_LOSS_COUNT,
};

U64 power_loss_count(const SimDisk& disk) {
    return disk.pending.length == 0 ? 1 : 2 + disk.pending.length * POWER_LOSS_COUNT;
}

// the sectors of `w` up to or from the middle one
static void apply_half(DynamicArray<U8>& bytes, const SimWrite& w, bool first) {
    U64 middle = (w.bytes.length / SIM_SECTOR_BYTES + 1) / 2 * SIM_SECTOR_BYTES;
    middle     = min(middle, w.bytes.length);
    if (first) {
        apply(bytes, w.offset, w.bytes.ptr, middle);
    } else if (middle < w.bytes.length) {
        apply(bytes, w.offset + middle, w.bytes.ptr + middle, w.bytes.length - middle);
    }
}

SimDisk after_power_loss(const SimDisk& disk, U64 outcome) {
    assert_true(outcome < power_loss_count(disk), "no such outcome");
    U64     target = outcome < 2 ? MAX_U64 : (outcome - 2) / POWER_LOSS_COUNT;
    U64     fate   = outcome < 2 ? outcome : (outcome - 2) % POWER_LOSS_COUNT;
    SimDisk left;
    for (const SimFile& f : disk.files) {
        push_back(left.files, SimFile{});
        copy_bytes(left.files[left.files.length - 1].durable, f.durable);
    }
    for (U64 i = 0; i < disk.pending.length; i++) {
        const SimWrite&   w     = disk.pending[i];
        DynamicArray<U8>& bytes = left.files[w.file_idx].durable;
        if (target == MAX_U64) {
            if (fate == 1) {
                apply(bytes, w);
            }
        } else if (i != target) {
            if (fate != OnlyThis) {
                apply(bytes, w);
            }
        } else if (fate == OnlyThis) {
            apply(bytes, w);
        } else if (fate != AllButThis && !w.resize) {
            if (fate == Garbage) {
                DynamicArray<U8> garbage;
                resize(garbage, w.bytes.length);
                os::memory_set(garbage.ptr, 0xA5, garbage.length);
                apply(bytes, w.offset, garbage.ptr, garbage.length);
            } else {
                apply_half(bytes, w, fate == FirstHalf);
            }
        }
    }
    for (SimFile& f : left.files) {
        copy_bytes(f.current, f.durable);
    }
    return left;
}

static U64 pending_count(const SimDisk& disk, U64 file_idx) {
    U64 count = 0;
    for (const SimWrite& w : disk.pending) {
        count += U64(w.file_idx == file_idx);
    }
    return count;
}

U64 failed_op_count(const SimDisk& before, const SimOp& op) {
    if (op.is_sync) {
        return 1 + pending_count(before, op.write.file_idx);
    }
    return op.write.resize ? 1 : 2;
}

SimDisk after_failed_op(const SimDisk& before, const SimOp& op, U64 outcome) {
    assert_true(outcome < failed_op_count(before, op), "no such outcome");
    SimDisk left = copy_files(before);
    if (op.is_sync) {
        // @note `current` keeps what was not written: it is clean in the cache
        settle_pending(left, op.write.file_idx, [&](U64 n) { return outcome > 0 && n != outcome - 1; });
    } else if (outcome == 1) {
        SimOp partial{.is_sync = false, .write = copy_write(op.write)};
        resize(partial.write.bytes, max(op.write.bytes.length / 2, 1_u64));
        apply_op(left, partial);
    }
    left.ops = 0;
    return left;
}

// ============================================================================
// io context
// ============================================================================
static void run_op(SimDisk& disk, SimOp op) {
    before_op(disk);
    apply_op(disk, op);
    if (disk.records) {
        push_back(disk.history, move(op));
    }
}

aio::FileIOContext sim_io_context(SimDisk* disk) {
    return aio::FileIOContext{
        aio::FileReadFunctor{[disk](os::Handle f, Rng1U64 rng, void* out) -> coroutine::Task<> {
            const SimFile& file = file_of(*disk, f);
            assert_true(rng.end <= file.current.length, "read past the end of a simulated file");
            os::memory_copy(out, file.current.ptr + rng.start, rng.end - rng.start);
            co_return;
        }},
        aio::FileWriteFunctor{[disk](os::Handle f, Rng1U64 rng, const void* in) -> coroutine::Task<> {
            SimWrite w{.file_idx = f.u64[0], .offset = rng.start, .bytes = {}, .resize = {}};
            apply(w.bytes, 0, static_cast<const U8*>(in), rng.end - rng.start);
            run_op(*disk, SimOp{.is_sync = false, .write = move(w)});
            co_return;
        }},
        aio::FileSyncFunctor{[disk](os::Handle f) -> coroutine::Task<> {
            run_op(*disk, SimOp{
                              .is_sync = true, .write = {.file_idx = f.u64[0], .offset = 0, .bytes = {}, .resize = {}}
            });
            co_return;
        }},
        aio::FileResizeFunctor{[disk](os::Handle f, U64 byte_count) {
            run_op(*disk, SimOp{
                              .is_sync = false, .write = {.file_idx = f.u64[0], .offset = 0, .bytes = {}, .resize = byte_count}
            });
        }},
        aio::FileSizeFunctor{[disk](os::Handle f) {
            return file_of(*disk, f).current.length;
        }},
    };
}
