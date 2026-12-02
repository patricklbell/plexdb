module;
#include <plexdb/macros/macros.h>
#include <plexdb/support/tracy/tracy.hpp>
#include <coroutine>

module plexdb.pager.wal;

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.coroutine;
import xxhash;

import plexdb.pager.types;

namespace plexdb::wal {
    static constexpr U64 HEADER_PAGE_IDX    = MAX_U64;
    static constexpr U64 ZERO_FILL_BYTES    = 1_mb;
    static constexpr U64 PROBE_CHUNK_BLOCKS = 256;

    static U64 header_blocks(U64 page_size, U64 frame_count) {
        return (sizeof(RecordHeader) + frame_count * sizeof(Descriptor) + page_size - 1) / page_size;
    }

    U64 record_blocks(U64 page_size, U64 frame_count) {
        return header_blocks(page_size, frame_count) + frame_count;
    }

    static U64 header_checksum(const Header& h) {
        XXHash64 x{0};
        x.add(&h.magic, sizeof(h.magic));
        x.add(&h.version, sizeof(h.version));
        x.add(&h.page_size, sizeof(h.page_size));
        x.add(&h.salt, sizeof(h.salt));
        x.add(&h.generation, sizeof(h.generation));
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
        x.add(&rh.frame_count, sizeof(rh.frame_count));
        x.add(&rh.flags, sizeof(rh.flags));
        x.add(descriptors, rh.frame_count * sizeof(Descriptor));
        return x.hash();
    }

    static U64 frame_checksum(U64 salt, U64 block, U64 page_idx, const U8* data, U64 page_size) {
        XXHash64 x{salt};
        x.add(&block, sizeof(block));
        x.add(&page_idx, sizeof(page_idx));
        x.add(data, page_size);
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
        UniquePtr<U8> block{os::allocate_zero(page_size)};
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
        UniquePtr<U8> zeros{os::allocate_zero(chunk)};
        for (U64 offset = start; offset < end; offset += chunk) {
            co_await aio::file_write(ctx, wal.file, Rng1U64{.start = offset, .end = min(offset + chunk, end)}, zeros.ptr);
        }
        co_await aio::file_sync(ctx, wal.file);
        wal.capacity_blocks = blocks;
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
        if (rh.frame_count == 0 || rh.frame_count > wal.capacity_blocks) {
            co_return false;
        }
        U64 hb = header_blocks(page_size, rh.frame_count);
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
        for (U64 i = 0; with_data && i < rh.frame_count; i++) {
            const U8* data = buf.ptr + (hb + i) * page_size;
            if (descriptors[i].checksum != frame_checksum(rh.salt, block + hb + i, descriptors[i].page_idx, data, page_size)) {
                co_return false;
            }
        }
        co_return true;
    }

    // a valid record of this generation written in a sync group after `bad_seq`: the group holding
    // bad_seq was synced before it was written, so the invalid record was damaged after it was durable
    static coroutine::Task<bool> later_group_exists(Wal& wal, aio::FileIOContext& ctx, U64 from_block, U64 bad_seq) {
        ZoneScopedN("wal::probe");
        U64              page_size = wal.header.page_size;
        UniquePtr<U8>    chunk{os::allocate(PROBE_CHUNK_BLOCKS * page_size)};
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

    Wal::Wal(os::Handle file, Sizing sizing)
        : file(file)
        , sizing(sizing) {
    }

    Wal::Wal(Wal&& other) noexcept
        : file(other.file)
        , sizing(other.sizing)
        , header(other.header)
        , header_slot(other.header_slot)
        , capacity_blocks(other.capacity_blocks)
        , end_block(other.end_block)
        , next_seq(other.next_seq)
        , group_seq(other.group_seq)
        , frame_count(other.frame_count)
        , wal_index(move(other.wal_index))
        , pending(move(other.pending)) {
        other.file        = os::zero_handle();
        other.frame_count = 0;
    }

    Wal& Wal::operator=(Wal&& other) noexcept {
        if (this != &other) {
            this->file            = other.file;
            this->sizing          = other.sizing;
            this->header          = other.header;
            this->header_slot     = other.header_slot;
            this->capacity_blocks = other.capacity_blocks;
            this->end_block       = other.end_block;
            this->next_seq        = other.next_seq;
            this->group_seq       = other.group_seq;
            this->frame_count     = other.frame_count;
            this->wal_index       = move(other.wal_index);
            this->pending         = move(other.pending);
            other.file            = os::zero_handle();
            other.frame_count     = 0;
        }
        return *this;
    }

    Wal::~Wal() {
    }

    coroutine::Task<> create(Wal& wal, aio::FileIOContext& ctx, U64 page_size, U64 generation) {
        assert_true(!os::is_zero_handle(wal.file), "wal::create requires valid file handle");
        assert_true(page_size >= sizeof(Header) && page_size >= sizeof(RecordHeader), "wal: page size too small for a header block");

        os::file_resize_zero(wal.file, 0);
        os::file_try_disable_cow(wal.file);

        wal.header = Header{
            .magic      = MAGIC,
            .version    = CURRENT_VERSION,
            .reserved   = {},
            .page_size  = page_size,
            .salt       = next_salt(wal.file.u64[0]),
            .generation = generation,
            .checksum   = 0,
        };
        wal.header.checksum = header_checksum(wal.header);
        wal.capacity_blocks = 0;
        begin_generation(wal);

        co_await grow_to(wal, ctx, initial_blocks(wal));
        co_await write_header_slot(wal, ctx, 0);
    }

    coroutine::Task<LoadResult> load(Wal& wal, aio::FileIOContext& ctx, U64 expected_page_size) {
        assert_true(!os::is_zero_handle(wal.file), "wal::load requires valid file handle");
        U64           page_size = expected_page_size;
        os::FileStats stats     = os::file_get_stats(wal.file);
        if (stats.byte_count == 0) {
            co_return LoadResult::Empty;
        }

        U64           head_bytes = min(stats.byte_count, HEADER_SLOTS * page_size);
        UniquePtr<U8> head{os::allocate_zero(HEADER_SLOTS * page_size)};
        co_await aio::file_read(ctx, wal.file, Rng1U64{.start = 0, .end = head_bytes}, head.ptr);

        Header copies[HEADER_SLOTS]{};
        bool   valid[HEADER_SLOTS]{};
        for (U64 slot = 0; slot < HEADER_SLOTS; slot++) {
            os::memory_copy(&copies[slot], head.ptr + slot * page_size, sizeof(Header));
            valid[slot] = stats.byte_count >= (slot + 1) * page_size && header_valid(copies[slot], page_size);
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
        wal.capacity_blocks = stats.byte_count / page_size;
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
            U64         hb          = header_blocks(page_size, rh.frame_count);
            const auto* descriptors = reinterpret_cast<const Descriptor*>(buf.ptr + sizeof(RecordHeader));
            for (U64 i = 0; i < rh.frame_count; i++) {
                insert(wal.pending, descriptors[i].page_idx, FrameRef{.block = block + hb + i, .checksum = descriptors[i].checksum});
            }
            block += hb + rh.frame_count;
            frames += rh.frame_count;
            seq++;
            if (rh.flags & RECORD_FLAG_COMMIT) {
                for (auto& pair : wal.pending) {
                    insert(wal.wal_index, pair.first, pair.second);
                }
                clear(wal.pending);
                committed_block = block;
                committed_seq   = seq;
                committed_count = frames;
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

    // doubles the file until a record of `frame_count` frames fits after the end
    static coroutine::Task<> reserve(Wal& wal, aio::FileIOContext& ctx, U64 frame_count) {
        U64 need   = wal.end_block + record_blocks(wal.header.page_size, frame_count);
        U64 target = max(wal.capacity_blocks, FIRST_RECORD_BLOCK + 1);
        while (target < need) {
            target *= 2;
        }
        co_await grow_to(wal, ctx, target);
    }

    static coroutine::Task<> write_record(Wal& wal, aio::FileIOContext& ctx, TArrayView<const PageWrite> page_writes, bool commit) {
        assert_true(!os::is_zero_handle(wal.file), "wal: writing frames requires valid file handle");
        U64 page_size = wal.header.page_size;
        U64 n         = page_writes.length;
        U64 hb        = header_blocks(page_size, n);
        co_await reserve(wal, ctx, n);

        U64 block = wal.end_block;
        U64 bytes = (hb + n) * page_size;
        // @note heap, not scratch: the write suspends while other transactions run
        UniquePtr<U8> record{os::allocate(bytes)};
        os::memory_zero(record.ptr, hb * page_size);
        auto* descriptors = reinterpret_cast<Descriptor*>(record.ptr + sizeof(RecordHeader));
        for (U64 i = 0; i < n; i++) {
            U64 page_idx  = page_writes[i].page_idx;
            U64 data_size = page_idx == HEADER_PAGE_IDX ? sizeof(pager::Header) : page_size;
            U8* data      = record.ptr + (hb + i) * page_size;
            os::memory_copy(data, page_writes[i].data, data_size);
            os::memory_zero(data + data_size, page_size - data_size);
            descriptors[i] = Descriptor{.page_idx = page_idx, .checksum = frame_checksum(wal.header.salt, block + hb + i, page_idx, data, page_size)};
        }
        RecordHeader rh{
            .salt        = wal.header.salt,
            .generation  = wal.header.generation,
            .seq         = wal.next_seq,
            .group_seq   = wal.group_seq,
            .frame_count = n,
            .flags       = commit ? RECORD_FLAG_COMMIT : 0,
            .checksum    = 0,
        };
        rh.checksum = record_checksum(block, rh, descriptors);
        os::memory_copy(record.ptr, &rh, sizeof(RecordHeader));

        co_await aio::file_write(ctx, wal.file, Rng1U64{.start = block * page_size, .end = block * page_size + bytes}, record.ptr);

        for (U64 i = 0; i < n; i++) {
            insert(wal.pending, descriptors[i].page_idx, FrameRef{.block = block + hb + i, .checksum = descriptors[i].checksum});
        }
        wal.end_block += hb + n;
        wal.next_seq++;
        wal.frame_count += n;
    }

    coroutine::Task<> append_frames(Wal& wal, aio::FileIOContext& ctx, TArrayView<const PageWrite> page_writes) {
        if (page_writes.length == 0) {
            co_return;
        }
        co_await write_record(wal, ctx, page_writes, false);
    }

    coroutine::Task<> commit(Wal& wal, aio::FileIOContext& ctx, TArrayView<const PageWrite> page_writes) {
        assert_true(page_writes.length > 0, "wal::commit: nothing to commit");
        co_await write_record(wal, ctx, page_writes, true);
        co_await aio::file_sync(ctx, wal.file);
        wal.group_seq = wal.next_seq;
        for (auto& pair : wal.pending) {
            insert(wal.wal_index, pair.first, pair.second);
        }
        clear(wal.pending);
    }

    coroutine::Task<> read_frame(Wal& wal, aio::FileIOContext& ctx, U64 page_idx, FrameRef ref, U8* data_out) {
        assert_true(!os::is_zero_handle(wal.file), "wal::read_frame requires valid file handle");
        U64 page_size = wal.header.page_size;
        // @note a reset can rotate the salt while this read is in flight
        U64 salt = wal.header.salt;
        co_await aio::file_read(ctx, wal.file, Rng1U64{.start = ref.block * page_size, .end = (ref.block + 1) * page_size}, data_out);
        assert_true_always(frame_checksum(salt, ref.block, page_idx, data_out, page_size) == ref.checksum, "WAL frame checksum mismatch: a committed frame was damaged after it was written");
    }

    coroutine::Task<> reset(Wal& wal, aio::FileIOContext& ctx, U64 generation) {
        assert_true(!os::is_zero_handle(wal.file), "wal::reset requires valid file handle");
        assert_true(generation > wal.header.generation, "wal::reset: generations only increase");
        U64 used_blocks       = wal.end_block;
        wal.header.salt       = next_salt(wal.header.salt);
        wal.header.generation = generation;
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
