module;
#include <plexdb/macros/macros.h>
#include <plexdb/support/tracy/tracy.hpp>
#include <coroutine>

module plexdb.pager.wal;

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.coroutine;
import plexdb.plugin;
import xxhash;

import plexdb.pager.types;

namespace plexdb::wal {
    static constexpr U64 ZERO_FILL_BYTES    = 1_mb;
    static constexpr U64 PROBE_CHUNK_BLOCKS = 256;

    static plugin::Producer wal_producer{"otlp.db.wal"};
    static plugin::Stat     stat_write_us{&wal_producer, "write.duration_us"};
    static plugin::Stat     stat_write_bytes{&wal_producer, "write.bytes"};
    static plugin::Stat     stat_sync_us{&wal_producer, "sync.duration_us"};

    static U64 header_blocks(U64 page_size, U64 page_count, U64 change_bytes) {
        return ceil_div(sizeof(RecordHeader) + page_count * sizeof(Descriptor) + change_bytes, page_size);
    }

    U64 record_blocks(U64 page_size, U64 frame_count) {
        return header_blocks(page_size, frame_count, 0) + frame_count;
    }

    // ========================================================================
    // changes
    // ========================================================================
    // the first word at or after `i` that differs
    static U64 next_difference(const U8* a, const U8* b, U64 i, U64 page_size) {
        constexpr U64 STEP = 64;
        auto          word = [](const U8* p) {
            return os::memory_cast<U64>(p);
        };
        while (i < page_size && i % STEP != 0) {
            if (word(a + i) != word(b + i)) {
                return i;
            }
            i += sizeof(U64);
        }
        for (; i < page_size; i += STEP) {
            U64 difference = 0;
            for (U64 j = 0; j < STEP; j += sizeof(U64)) {
                difference |= word(a + i + j) ^ word(b + i + j);
            }
            if (difference != 0) {
                break;
            }
        }
        while (i < page_size && word(a + i) == word(b + i)) {
            i += sizeof(U64);
        }
        return i;
    }

    // Appends the extents in which `after` differs from `before`, at least one. False when they
    // take more than `limit` bytes, and nothing is appended.
    static bool append_changes(DynamicArray<U8>& out, const U8* before, const U8* after, U64 page_size, U64 limit) {
        constexpr U64 MAX_GAP = 2 * sizeof(Extent); // extents closer than this become one
        U64           start   = out.length;
        U64           first   = next_difference(before, after, 0, page_size);
        do {
            U64 end  = min(first + sizeof(U64), page_size);
            U64 next = next_difference(before, after, end, page_size);
            while (next < page_size && next - end <= MAX_GAP) {
                end  = next + sizeof(U64);
                next = next_difference(before, after, end, page_size);
            }
            Extent extent{.offset = U32(first), .length = U32(end - first)};
            U64    at = out.length;
            if (at - start + sizeof(extent) + extent.length > limit) {
                resize(out, start);
                return false;
            }
            resize(out, at + sizeof(extent) + extent.length);
            os::memory_copy(out.ptr + at, &extent, sizeof(extent));
            os::memory_copy(out.ptr + at + sizeof(extent), after + first, extent.length);
            first = next;
        } while (first < page_size);
        return true;
    }

    static void apply_changes(U8* page, U64 page_size, const U8* changes, U64 byte_count) {
        for (U64 at = 0; at < byte_count;) {
            Extent extent = os::memory_cast<Extent>(changes + at);
            at += sizeof(extent);
            assert_true_always(at + extent.length <= byte_count && U64(extent.offset) + extent.length <= page_size, "WAL changes reach past their page");
            os::memory_copy(page + extent.offset, changes + at, extent.length);
            at += extent.length;
        }
    }

    static U64 header_checksum(const Header& h) {
        XXHash64 x{0};
        x.add(&h.magic, sizeof(h.magic));
        x.add(&h.version, sizeof(h.version));
        x.add(&h.page_size, sizeof(h.page_size));
        x.add(&h.database_id, sizeof(h.database_id));
        x.add(&h.salt, sizeof(h.salt));
        x.add(&h.generation, sizeof(h.generation));
        x.add(&h.timestamp, sizeof(h.timestamp));
        return x.hash();
    }

    static bool header_valid(const Header& h, U64 page_size) {
        return h.magic == MAGIC && h.version == CURRENT_VERSION && h.page_size == page_size && h.checksum == header_checksum(h);
    }

    static U64 record_checksum(U64 block, const RecordHeader& rh, const Descriptor* descriptors) {
        XXHash64 x{rh.salt};
        x.add(&block, sizeof(block));
        x.add(&rh.salt, sizeof(rh.salt));
        x.add(&rh.generation, sizeof(rh.generation));
        x.add(&rh.seq, sizeof(rh.seq));
        x.add(&rh.group_seq, sizeof(rh.group_seq));
        x.add(&rh.page_count, sizeof(rh.page_count));
        x.add(&rh.change_bytes, sizeof(rh.change_bytes));
        x.add(&rh.frame_count, sizeof(rh.frame_count));
        x.add(&rh.flags, sizeof(rh.flags));
        x.add(&rh.timestamp, sizeof(rh.timestamp));
        x.add(descriptors, rh.page_count * sizeof(Descriptor));
        return x.hash();
    }

    // `position`: the data block of a frame, or the file offset of changes
    static U64 data_checksum(U64 salt, U64 position, U64 page_idx, const U8* data, U64 byte_count) {
        XXHash64 x{salt};
        x.add(&position, sizeof(position));
        x.add(&page_idx, sizeof(page_idx));
        x.add(data, byte_count);
        return x.hash();
    }

    static U64 next_salt(U64 salt) {
        U64 seed = static_cast<U64>(os::monotonic_us());
        U64 next = XXHash64::hash(&salt, sizeof(salt), seed);
        return next + U64(next == salt);
    }

    static void begin_generation(Wal& wal) {
        wal.end_block   = FIRST_RECORD_BLOCK;
        wal.next_seq    = 0;
        wal.group_seq   = 0;
        wal.frame_count = 0;
        clear(wal.pending);
        clear(wal.wal_index);
    }

    static coroutine::Task<> write_header_slot(Wal& wal, aio::FileIOContext& ctx, U64 slot) {
        U64           page_size = wal.header.page_size;
        UniquePtr<U8> block{os::allocate_zero(page_size), page_size};
        os::memory_copy(block.ptr, &wal.header, sizeof(Header));
        co_await aio::file_write(ctx, wal.file, Rng1U64{.start = slot * page_size, .end = (slot + 1) * page_size}, block.ptr);
        co_await aio::file_sync(ctx, wal.file);
        wal.header_slot = slot;
    }

    static U64 initial_blocks(const Wal& wal) {
        return max(wal.sizing.initial_bytes / wal.header.page_size, FIRST_RECORD_BLOCK + 1);
    }

    // writes real zeros, so later overwrites change no extent state and a sync needs no metadata
    static coroutine::Task<> grow_to(Wal& wal, aio::FileIOContext& ctx, U64 blocks) {
        if (blocks <= wal.capacity_blocks) {
            co_return;
        }
        ZoneScopedN("wal::grow");
        ZoneValue(blocks);
        U64           page_size = wal.header.page_size;
        U64           start     = wal.capacity_blocks * page_size;
        U64           end       = blocks * page_size;
        U64           chunk     = min(ZERO_FILL_BYTES, end - start);
        UniquePtr<U8> zeros{os::allocate_zero(chunk), chunk};
        for (U64 offset = start; offset < end; offset += chunk) {
            co_await aio::file_write(ctx, wal.file, Rng1U64{.start = offset, .end = min(offset + chunk, end)}, zeros.ptr);
        }
        co_await aio::file_sync(ctx, wal.file);
        wal.capacity_blocks = blocks;
    }

    // calls `fn` with each page of the record at `block`, whose descriptors are valid
    static void for_each_page(const Wal& wal, U64 block, const RecordHeader& rh, const Descriptor* descriptors, auto&& fn) {
        U64 page_size = wal.header.page_size;
        U64 frame     = block + header_blocks(page_size, rh.page_count, rh.change_bytes);
        U64 offset    = block * page_size + sizeof(RecordHeader) + rh.page_count * sizeof(Descriptor);
        for (U64 i = 0; i < rh.page_count; i++) {
            const Descriptor& d = descriptors[i];
            if (d.change_bytes == 0) {
                fn(Wal::Written{
                    .page_idx = d.page_idx, .frame = {.block = frame, .checksum = d.checksum},
                         .changes = {}
                });
                frame++;
            } else {
                fn(Wal::Written{
                    .page_idx = d.page_idx, .frame = {},
                         .changes = {.offset = offset, .byte_count = d.change_bytes, .checksum = d.checksum}
                });
                offset += d.change_bytes;
            }
        }
    }

    // moves the pending pages to the index; false when there are changes to a page without a frame
    static bool index_pending(Wal& wal) {
        bool valid = true;
        for (const Wal::Written& written : wal.pending) {
            if (written.changes.byte_count == 0) {
                insert(wal.wal_index, written.page_idx, LoggedPage{.frame = written.frame, .changes = {}});
            } else if (LoggedPage* page = find(wal.wal_index, written.page_idx)) {
                push_back(page->changes, written.changes);
                page->change_bytes += written.changes.byte_count;
            } else {
                valid = false;
            }
        }
        clear(wal.pending);
        return valid;
    }

    // reads the record at `block` into buf and checks it against its own salt; with_data also
    // checks every data block
    static coroutine::Task<bool> read_record(Wal& wal, aio::FileIOContext& ctx, U64 block, bool with_data, RecordHeader& rh, DynamicArray<U8>& buf) {
        U64 page_size = wal.header.page_size;
        if (block >= wal.capacity_blocks) {
            co_return false;
        }
        resize(buf, page_size);
        co_await aio::file_read(ctx, wal.file, Rng1U64{.start = block * page_size, .end = (block + 1) * page_size}, buf.ptr);
        os::memory_copy(&rh, buf.ptr, sizeof(RecordHeader));
        U64 capacity_bytes = wal.capacity_blocks * page_size;
        if (rh.page_count == 0 || rh.page_count > capacity_bytes || rh.change_bytes > capacity_bytes || rh.frame_count > rh.page_count) {
            co_return false;
        }
        U64 hb = header_blocks(page_size, rh.page_count, rh.change_bytes);
        if (block + hb + rh.frame_count > wal.capacity_blocks) {
            co_return false;
        }
        U64 total = hb + U64(with_data) * rh.frame_count;
        if (total > 1) {
            resize(buf, total * page_size);
            co_await aio::file_read(ctx, wal.file, Rng1U64{.start = block * page_size, .end = (block + total) * page_size}, buf.ptr);
        }
        const auto* descriptors = reinterpret_cast<const Descriptor*>(buf.ptr + sizeof(RecordHeader));
        if (rh.checksum != record_checksum(block, rh, descriptors)) {
            co_return false;
        }
        bool valid = true;
        for_each_page(wal, block, rh, descriptors, [&](const Wal::Written& page) {
            if (!with_data) {
                return;
            }
            bool is_frame = page.changes.byte_count == 0;
            U64  position = is_frame ? page.frame.block : page.changes.offset;
            U64  offset   = (is_frame ? position * page_size : position) - block * page_size;
            U64  bytes    = is_frame ? page_size : page.changes.byte_count;
            U64  expected = is_frame ? page.frame.checksum : page.changes.checksum;
            valid         = valid && expected == data_checksum(rh.salt, position, page.page_idx, buf.ptr + offset, bytes);
        });
        co_return valid;
    }

    // a valid record of this generation written in a sync group after `bad_seq`: the group holding
    // bad_seq was synced before it was written, so the invalid record was damaged after it was durable
    static coroutine::Task<bool> later_group_exists(Wal& wal, aio::FileIOContext& ctx, U64 from_block, U64 bad_seq) {
        ZoneScopedN("wal::probe");
        U64              page_size = wal.header.page_size;
        UniquePtr<U8>    chunk{os::allocate(PROBE_CHUNK_BLOCKS * page_size), PROBE_CHUNK_BLOCKS * page_size};
        DynamicArray<U8> buf;
        RecordHeader     rh{};
        for (U64 first = from_block; first < wal.capacity_blocks; first += PROBE_CHUNK_BLOCKS) {
            U64 count = min(PROBE_CHUNK_BLOCKS, wal.capacity_blocks - first);
            co_await aio::file_read(ctx, wal.file, Rng1U64{.start = first * page_size, .end = (first + count) * page_size}, chunk.ptr);
            for (U64 i = 0; i < count; i++) {
                RecordHeader candidate{};
                os::memory_copy(&candidate, chunk.ptr + i * page_size, sizeof(RecordHeader));
                if (candidate.salt != wal.header.salt || candidate.generation != wal.header.generation || candidate.group_seq <= bad_seq) {
                    continue;
                }
                if (co_await read_record(wal, ctx, first + i, false, rh, buf)) {
                    co_return true;
                }
            }
        }
        co_return false;
    }

    coroutine::Task<> create(Wal& wal, aio::FileIOContext& ctx, U64 page_size, U64 database_id, U64 generation) {
        assert_true(!os::is_zero_handle(wal.file), "wal::create requires valid file handle");
        assert_true(page_size >= sizeof(Header) && page_size >= sizeof(RecordHeader), "wal: page size too small for a header block");

        os::file_resize_zero(wal.file, 0);

        wal.header = Header{
            .magic       = MAGIC,
            .version     = CURRENT_VERSION,
            .reserved    = {},
            .page_size   = page_size,
            .database_id = database_id,
            .salt        = next_salt(wal.file.u64[0]),
            .generation  = generation,
            .timestamp   = 0,
            .checksum    = 0,
        };
        wal.header.checksum = header_checksum(wal.header);
        wal.capacity_blocks = 0;
        begin_generation(wal);

        co_await grow_to(wal, ctx, initial_blocks(wal));
        co_await write_header_slot(wal, ctx, 0);
    }

    coroutine::Task<LoadResult> load(Wal& wal, aio::FileIOContext& ctx, U64 expected_page_size) {
        assert_true(!os::is_zero_handle(wal.file), "wal::load requires valid file handle");
        U64 page_size  = expected_page_size;
        U64 file_bytes = os::file_get_stats(wal.file).byte_count;
        if (file_bytes == 0) {
            co_return LoadResult::Empty;
        }

        // @note an earlier process may have stopped before its sync; the next header write replaces
        // the older copy, so the one read here must be durable
        co_await aio::file_sync(ctx, wal.file);

        U64           head_bytes = min(file_bytes, HEADER_SLOTS * page_size);
        UniquePtr<U8> head{os::allocate_zero(HEADER_SLOTS * page_size), HEADER_SLOTS * page_size};
        co_await aio::file_read(ctx, wal.file, Rng1U64{.start = 0, .end = head_bytes}, head.ptr);

        Header copies[HEADER_SLOTS]{};
        bool   valid[HEADER_SLOTS]{};
        for (U64 slot = 0; slot < HEADER_SLOTS; slot++) {
            os::memory_copy(&copies[slot], head.ptr + slot * page_size, sizeof(Header));
            valid[slot] = file_bytes >= (slot + 1) * page_size && header_valid(copies[slot], page_size);
        }
        if (!valid[0] && !valid[1]) {
            bool all_zero = true;
            for (U64 i = 0; i < head_bytes; i++) {
                all_zero &= head.ptr[i] == 0;
            }
            if (all_zero) {
                co_return LoadResult::Empty;
            }
            // earlier formats kept one header at offset 0
            if (copies[0].magic == MAGIC && copies[0].version != CURRENT_VERSION) {
                co_return LoadResult::Unsupported;
            }
            co_return LoadResult::Corrupt;
        }

        U64 slot            = U64(valid[1] && (!valid[0] || copies[1].generation > copies[0].generation));
        wal.header          = copies[slot];
        wal.header_slot     = slot;
        wal.capacity_blocks = file_bytes / page_size;
        wal.timestamp       = wal.header.timestamp;
        begin_generation(wal);

        DynamicArray<U8> buf;
        RecordHeader     rh{};
        // records of a newer generation than the chosen header: its newer copy was damaged after use
        if (co_await read_record(wal, ctx, FIRST_RECORD_BLOCK, false, rh, buf) && rh.generation > wal.header.generation) {
            co_return LoadResult::Corrupt;
        }

        U64 block           = FIRST_RECORD_BLOCK;
        U64 seq             = 0;
        U64 frames          = 0;
        U64 committed_block = FIRST_RECORD_BLOCK;
        U64 committed_seq   = 0;
        U64 committed_count = 0;
        while (co_await read_record(wal, ctx, block, true, rh, buf)) {
            if (rh.salt != wal.header.salt || rh.generation != wal.header.generation || rh.seq != seq || rh.group_seq > seq) {
                break;
            }
            const auto* descriptors = reinterpret_cast<const Descriptor*>(buf.ptr + sizeof(RecordHeader));
            for_each_page(wal, block, rh, descriptors, [&](const Wal::Written& page) { push_back(wal.pending, page); });
            block += header_blocks(page_size, rh.page_count, rh.change_bytes) + rh.frame_count;
            frames += rh.frame_count;
            seq++;
            if (rh.flags & RECORD_FLAG_COMMIT) {
                if (!index_pending(wal)) {
                    clear(wal.wal_index);
                    co_return LoadResult::Corrupt;
                }
                committed_block = block;
                committed_seq   = seq;
                committed_count = frames;
                wal.timestamp   = max(wal.timestamp, rh.timestamp);
            }
        }
        clear(wal.pending);

        if (co_await later_group_exists(wal, ctx, block + 1, seq)) {
            clear(wal.wal_index);
            co_return LoadResult::Corrupt;
        }

        wal.end_block   = committed_block;
        wal.next_seq    = committed_seq;
        wal.group_seq   = committed_seq;
        wal.frame_count = committed_count;
        co_return LoadResult::Loaded;
    }

    // doubles the file until `blocks` fit after the end
    static coroutine::Task<> reserve(Wal& wal, aio::FileIOContext& ctx, U64 blocks) {
        U64 need   = wal.end_block + blocks;
        U64 target = max(wal.capacity_blocks, FIRST_RECORD_BLOCK + 1);
        while (target < need) {
            target *= 2;
        }
        co_await grow_to(wal, ctx, target);
    }

    // appends what changed in the page to `changes` and returns its size, or 0 to log all of it
    static U64 encode_page(const Wal& wal, const PageWrite& write, DynamicArray<U8>& changes) {
        U64               page_size = wal.header.page_size;
        const LoggedPage* logged    = write.committed != nullptr ? find(wal.wal_index, write.page_idx) : nullptr;
        if (logged == nullptr || logged->changes.length >= MAX_CHANGES || logged->change_bytes >= MAX_CHANGE_BYTES_FACTOR * page_size) {
            return 0;
        }
        U64 before = changes.length;
        append_changes(changes, write.committed, write.data, page_size, page_size / 2);
        return changes.length - before;
    }

    static coroutine::Task<> write_record(Wal& wal, aio::FileIOContext& ctx, TArrayView<const PageWrite> page_writes, bool commit, S64 timestamp) {
        assert_true(!os::is_zero_handle(wal.file), "wal: writing frames requires valid file handle");
        U64 page_size = wal.header.page_size;
        U64 n         = page_writes.length;

        // @note heap, not scratch: the write suspends while other transactions run
        DynamicArray<Descriptor> descriptors;
        DynamicArray<U8>         changes;
        reserve(descriptors, n);
        U64 frame_count = 0;
        {
            ZoneScopedN("wal::encode");
            ZoneValue(n);
            for (const PageWrite& write : page_writes) {
                assert_true(write.committed == nullptr || wal.pending.length == 0, "changes are relative to the last commit");
                U64 change_bytes = encode_page(wal, write, changes);
                push_back(descriptors, Descriptor{.page_idx = write.page_idx, .change_bytes = change_bytes, .checksum = 0});
                frame_count += U64(change_bytes == 0);
            }
        }
        U64 hb = header_blocks(page_size, n, changes.length);
        co_await reserve(wal, ctx, hb + frame_count);

        RecordHeader rh{
            .salt         = wal.header.salt,
            .generation   = wal.header.generation,
            .seq          = wal.next_seq,
            .group_seq    = wal.group_seq,
            .page_count   = U32(n),
            .change_bytes = U32(changes.length),
            .frame_count  = U32(frame_count),
            .flags        = U32(commit ? RECORD_FLAG_COMMIT : 0),
            .timestamp    = timestamp,
            .checksum     = 0,
        };
        U64           block      = wal.end_block;
        U64           byte_count = (hb + frame_count) * page_size;
        U64           head_bytes = sizeof(rh) + n * sizeof(Descriptor);
        UniquePtr<U8> record{os::allocate(byte_count), byte_count};
        os::memory_copy(record.ptr + head_bytes, changes.ptr, changes.length);
        os::memory_zero(record.ptr + head_bytes + changes.length, hb * page_size - head_bytes - changes.length);
        {
            ZoneScopedN("wal::checksum");
            U64 i = 0;
            for_each_page(wal, block, rh, descriptors.ptr, [&](const Wal::Written& page) {
                if (page.changes.byte_count == 0) {
                    U8* data = record.ptr + (page.frame.block - block) * page_size;
                    os::memory_copy(data, page_writes[i].data, page_size);
                    descriptors[i].checksum = data_checksum(rh.salt, page.frame.block, page.page_idx, data, page_size);
                } else {
                    const U8* data          = record.ptr + (page.changes.offset - block * page_size);
                    descriptors[i].checksum = data_checksum(rh.salt, page.changes.offset, page.page_idx, data, page.changes.byte_count);
                }
                i++;
            });
        }
        rh.checksum = record_checksum(block, rh, descriptors.ptr);
        os::memory_copy(record.ptr, &rh, sizeof(rh));
        os::memory_copy(record.ptr + sizeof(rh), descriptors.ptr, n * sizeof(Descriptor));

        S64 write_start = os::monotonic_us();
        co_await aio::file_write(ctx, wal.file, Rng1U64{.start = block * page_size, .end = block * page_size + byte_count}, record.ptr);
        plugin::stat(stat_write_us, os::monotonic_us() - write_start);
        plugin::stat(stat_write_bytes, byte_count);

        for_each_page(wal, block, rh, descriptors.ptr, [&](const Wal::Written& page) { push_back(wal.pending, page); });
        wal.end_block += hb + frame_count;
        wal.next_seq++;
        wal.frame_count += frame_count;
    }

    coroutine::Task<> append_frames(Wal& wal, aio::FileIOContext& ctx, TArrayView<const PageWrite> page_writes) {
        if (page_writes.length == 0) {
            co_return;
        }
        co_await write_record(wal, ctx, page_writes, false, 0);
    }

    coroutine::Task<> commit(Wal& wal, aio::FileIOContext& ctx, TArrayView<const PageWrite> page_writes, S64 timestamp) {
        assert_true(page_writes.length > 0, "wal::commit: nothing to commit");
        co_await write_record(wal, ctx, page_writes, true, timestamp);
        S64 sync_start = os::monotonic_us();
        co_await aio::file_sync(ctx, wal.file);
        plugin::stat(stat_sync_us, os::monotonic_us() - sync_start);
        ZoneScopedN("wal::index");
        wal.group_seq = wal.next_seq;
        wal.timestamp = max(wal.timestamp, timestamp);
        bool indexed  = index_pending(wal);
        assert_true_always(indexed, "logged changes to a page the WAL does not hold");
    }

    coroutine::Task<> read_page(Wal& wal, aio::FileIOContext& ctx, U64 page_idx, LoggedPage page, U8* data_out) {
        assert_true(!os::is_zero_handle(wal.file), "wal::read_page requires valid file handle");
        U64 page_size = wal.header.page_size;
        // @note a reset can rotate the salt while this read is in flight
        U64      salt  = wal.header.salt;
        FrameRef frame = page.frame;
        co_await aio::file_read(ctx, wal.file, Rng1U64{.start = frame.block * page_size, .end = (frame.block + 1) * page_size}, data_out);
        assert_true_always(data_checksum(salt, frame.block, page_idx, data_out, page_size) == frame.checksum, "WAL frame checksum mismatch: a committed frame was damaged after it was written");

        DynamicArray<U8> buf;
        for (const ChangesRef& changes : page.changes) {
            U64 start = changes.offset / page_size * page_size;
            U64 end   = ceil_div(changes.offset + changes.byte_count, page_size) * page_size;
            resize(buf, end - start);
            co_await aio::file_read(ctx, wal.file, Rng1U64{.start = start, .end = end}, buf.ptr);
            const U8* data = buf.ptr + (changes.offset - start);
            assert_true_always(data_checksum(salt, changes.offset, page_idx, data, changes.byte_count) == changes.checksum, "WAL changes checksum mismatch: committed changes were damaged after they were written");
            apply_changes(data_out, page_size, data, changes.byte_count);
        }
    }

    coroutine::Task<> reset(Wal& wal, aio::FileIOContext& ctx, U64 generation, S64 timestamp) {
        assert_true(!os::is_zero_handle(wal.file), "wal::reset requires valid file handle");
        assert_true(generation > wal.header.generation, "wal::reset: generations only increase");
        U64 used_blocks       = wal.end_block;
        wal.header.salt       = next_salt(wal.header.salt);
        wal.header.generation = generation;
        wal.header.timestamp  = timestamp;
        wal.timestamp         = timestamp;
        wal.header.checksum   = header_checksum(wal.header);
        co_await write_header_slot(wal, ctx, wal.header_slot ^ 1);
        begin_generation(wal);

        // @note a burst leaves the file large; shrink once the generation that needed it used under
        // a quarter, to the smallest doubling of the initial size with room for twice that use
        U64 target = initial_blocks(wal);
        while (target < 2 * used_blocks) {
            target *= 2;
        }
        if (4 * used_blocks < wal.capacity_blocks && target < wal.capacity_blocks) {
            ZoneScopedN("wal::shrink");
            os::file_resize_zero(wal.file, target * wal.header.page_size);
            co_await aio::file_sync(ctx, wal.file);
            wal.capacity_blocks = target;
        }
    }
}
