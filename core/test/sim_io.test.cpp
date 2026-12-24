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
    disk.ops++;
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

aio::FileIOContext sim_io_context(SimDisk* disk) {
    return aio::FileIOContext{
        aio::FileReadFunctor{[disk](os::Handle f, Rng1U64 rng, void* out) -> coroutine::Task<> {
            const SimFile& file = file_of(*disk, f);
            assert_true(rng.end <= file.current.length, "read past the end of a simulated file");
            os::memory_copy(out, file.current.ptr + rng.start, rng.end - rng.start);
            co_return;
        }},
        aio::FileWriteFunctor{[disk](os::Handle f, Rng1U64 rng, const void* in) -> coroutine::Task<> {
            before_op(*disk);
            SimWrite w{.file_idx = f.u64[0], .offset = rng.start, .bytes = {}, .resize = {}};
            apply(w.bytes, 0, static_cast<const U8*>(in), rng.end - rng.start);
            apply(file_of(*disk, f).current, rng.start, w.bytes.ptr, w.bytes.length);
            push_back(disk->pending, move(w));
            co_return;
        }},
        aio::FileSyncFunctor{[disk](os::Handle f) -> coroutine::Task<> {
            before_op(*disk);
            DynamicArray<SimWrite> kept;
            for (SimWrite& w : disk->pending) {
                if (w.file_idx != f.u64[0]) {
                    push_back(kept, move(w));
                }
            }
            disk->pending = move(kept);
            SimFile& file = file_of(*disk, f);
            copy_bytes(file.durable, file.current);
            co_return;
        }},
        aio::FileResizeFunctor{[disk](os::Handle f, U64 byte_count) {
            before_op(*disk);
            resize_zero(file_of(*disk, f).current, byte_count);
            push_back(disk->pending, SimWrite{.file_idx = f.u64[0], .offset = 0, .bytes = {}, .resize = byte_count});
        }},
        aio::FileSizeFunctor{[disk](os::Handle f) {
            return file_of(*disk, f).current.length;
        }},
    };
}
