module;
#include <coroutine>

export module plexdb.test.sim_io;

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.coroutine;

using namespace plexdb;

export {
    struct SimRng {
        U64 state = 0x9E3779B97F4A7C15;
    };

    inline U64 next(SimRng & rng) {
        rng.state ^= rng.state << 13;
        rng.state ^= rng.state >> 7;
        rng.state ^= rng.state << 17;
        return rng.state;
    }

    inline U64 below(SimRng & rng, U64 n) {
        return next(rng) % n;
    }

    inline constexpr U64 SIM_SECTOR_BYTES = 512;

    struct SimFile {
        os::Handle       file = os::zero_handle();
        DynamicArray<U8> durable; // as of the last sync
        DynamicArray<U8> crashed; // as left by the crash, once captured
    };

    // written but not yet synced
    struct SimWrite {
        U64              file_idx = 0;
        U64              offset   = 0;
        DynamicArray<U8> bytes;
    };

    // A disk that loses unsynced writes on power loss. Reads and writes go to the real files, and a
    // sync makes a file's current contents durable. Just before op `crash_at` (a write or sync to a
    // tracked file) it captures what the disk could hold after a crash: the durable bytes with each
    // pending write dropped, applied, or applied to a random subset of its sectors.
    // @note resizes go straight to the OS, so they become durable with the next sync of the file
    // @note tracked files are never synced to the OS: the crash image is the durable copy
    struct SimDisk {
        DynamicArray<SimFile>  files;
        DynamicArray<SimWrite> pending;
        U64                    ops      = 0;
        U64                    crash_at = MAX_U64;
        bool                   crashed  = false;
        SimRng                 rng;
    };

    inline DynamicArray<U8> sim_read_all(os::Handle file) {
        DynamicArray<U8> bytes;
        U64              size = os::file_get_stats(file).byte_count;
        resize(bytes, size);
        if (size > 0) {
            os::file_read(file, Rng1U64{.start = 0, .end = size}, bytes.ptr);
        }
        return bytes;
    }

    inline void track(SimDisk & disk, os::Handle file) {
        push_back(disk.files, SimFile{.file = file, .durable = sim_read_all(file), .crashed = {}});
    }

    inline U64 sim_file_idx(const SimDisk& disk, os::Handle file) {
        for (U64 i = 0; i < disk.files.length; i++) {
            if (disk.files[i].file == file) {
                return i;
            }
        }
        return MAX_U64;
    }

    inline void sim_apply(DynamicArray<U8> & bytes, U64 offset, const U8* data, U64 length) {
        U64 old_length = bytes.length;
        if (offset + length > old_length) {
            resize(bytes, offset + length);
            os::memory_zero(bytes.ptr + old_length, bytes.length - old_length);
        }
        os::memory_copy(bytes.ptr + offset, data, length);
    }

    inline void capture_crash(SimDisk & disk) {
        for (SimFile& f : disk.files) {
            clear(f.crashed);
            sim_apply(f.crashed, 0, f.durable.ptr, f.durable.length);
        }
        for (const SimWrite& w : disk.pending) {
            DynamicArray<U8>& image = disk.files[w.file_idx].crashed;
            switch (below(disk.rng, 3)) {
                case 0:
                    break;
                case 1:
                    sim_apply(image, w.offset, w.bytes.ptr, w.bytes.length);
                    break;
                default:
                    for (U64 at = 0; at < w.bytes.length; at += SIM_SECTOR_BYTES) {
                        if (below(disk.rng, 2) == 0) {
                            sim_apply(image, w.offset + at, w.bytes.ptr + at, min(SIM_SECTOR_BYTES, w.bytes.length - at));
                        }
                    }
                    break;
            }
        }
        disk.crashed = true;
    }

    inline void sim_before_op(SimDisk & disk) {
        if (!disk.crashed && disk.ops == disk.crash_at) {
            capture_crash(disk);
        }
        disk.ops++;
    }

    // a crash after every op so far, if none was captured
    inline void finish(SimDisk & disk) {
        if (!disk.crashed) {
            capture_crash(disk);
        }
    }

    inline aio::FileIOContext sim_io_context(SimDisk * disk) {
        return aio::FileIOContext{
            aio::FileReadFunctor{[](os::Handle f, Rng1U64 rng, void* out) -> coroutine::Task<> {
                os::file_read(f, rng, out);
                co_return;
            }},
            aio::FileWriteFunctor{[disk](os::Handle f, Rng1U64 rng, const void* in) -> coroutine::Task<> {
                U64 idx = sim_file_idx(*disk, f);
                if (idx != MAX_U64) {
                    sim_before_op(*disk);
                    SimWrite w{.file_idx = idx, .offset = rng.start, .bytes = {}};
                    sim_apply(w.bytes, 0, static_cast<const U8*>(in), rng.end - rng.start);
                    push_back(disk->pending, move(w));
                }
                os::file_write(f, rng, in);
                co_return;
            }},
            aio::FileSyncFunctor{[disk](os::Handle f) -> coroutine::Task<> {
                U64 idx = sim_file_idx(*disk, f);
                if (idx != MAX_U64) {
                    sim_before_op(*disk);
                    DynamicArray<SimWrite> kept;
                    for (SimWrite& w : disk->pending) {
                        if (w.file_idx != idx) {
                            push_back(kept, move(w));
                        }
                    }
                    disk->pending            = move(kept);
                    disk->files[idx].durable = sim_read_all(f);
                    co_return;
                }
                os::file_sync(f);
            }},
        };
    }

    // a fresh temporary file holding `bytes`
    inline os::File sim_write_image(const DynamicArray<U8>& bytes) {
        os::File file{os::file_tmp()};
        if (bytes.length > 0) {
            os::file_write(file, Rng1U64{.start = 0, .end = bytes.length}, bytes.ptr);
        }
        return file;
    }
}
