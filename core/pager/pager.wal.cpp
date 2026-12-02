module;
#include <plexdb/macros/macros.h>
#include <coroutine>

module plexdb.pager.wal;

import plexdb.base;
import plexdb.os;
import plexdb.threads;
import plexdb.arena;
import plexdb.aio;
import plexdb.coroutine;
import xxhash;

import plexdb.pager.types;

namespace plexdb::wal {
    static constexpr U64 HEADER_FRAME_IDX = MAX_U64;

    static U64 frame_data_size(const Wal& wal, U64 page_idx) {
        return page_idx == HEADER_FRAME_IDX ? sizeof(pager::Header) : wal.header.page_size;
    }

    static U64 frame_stride(const Wal& wal) {
        return sizeof(Frame) + wal.header.page_size;
    }

    static U64 frame_offset(const Wal& wal, U64 frame_idx) {
        return sizeof(Header) + frame_idx * frame_stride(wal);
    }

    static U64 frame_checksum(U64 salt, U64 frame_idx, U64 page_idx, U64 flags, const U8* data, U64 data_size) {
        XXHash64 h{salt};
        h.add(&frame_idx, sizeof(frame_idx));
        h.add(&page_idx, sizeof(page_idx));
        h.add(&flags, sizeof(flags));
        h.add(data, data_size);
        return h.hash();
    }

    static U64 next_salt(U64 salt) {
        U64 seed = static_cast<U64>(os::monotonic_us());
        U64 next = XXHash64::hash(&salt, sizeof(salt), seed);
        return next + U64(next == salt);
    }

    static coroutine::Task<> write_header(Wal& wal, aio::FileIOContext& ctx) {
        co_await aio::file_write(ctx, wal.file, Rng1U64{.start = 0, .end = sizeof(Header)}, &wal.header);
        co_await aio::file_sync(ctx, wal.file);
    }

    Wal::Wal(os::Handle file)
        : file(file) {
    }

    Wal::Wal(os::Handle file, const Header& header)
        : file(file)
        , header(header) {
    }

    Wal::Wal(Wal&& other) noexcept
        : file(other.file)
        , header(other.header)
        , frame_count(other.frame_count)
        , wal_index(move(other.wal_index)) {
        other.file        = os::zero_handle();
        other.frame_count = 0;
    }

    Wal& Wal::operator=(Wal&& other) noexcept {
        if (this != &other) {
            this->file        = other.file;
            this->header      = other.header;
            this->frame_count = other.frame_count;
            this->wal_index   = move(other.wal_index);
            other.file        = os::zero_handle();
            other.frame_count = 0;
        }
        return *this;
    }

    Wal::~Wal() {
    }

    coroutine::Task<Header> create(aio::FileIOContext& ctx, os::Handle file, U64 page_size, U32 generation) {
        assert_true(!os::is_zero_handle(file), "wal::create requires valid file handle");

        Header header{
            .magic      = MAGIC,
            .version    = CURRENT_VERSION,
            .reserved   = 0,
            .generation = generation,
            .page_size  = page_size,
            .salt       = next_salt(file.u64[0]),
        };
        os::file_resize_zero(file, sizeof(Header));
        co_await aio::file_write(ctx, file, Rng1U64{.start = 0, .end = sizeof(Header)}, &header);
        co_await aio::file_sync(ctx, file);

        co_return header;
    }

    coroutine::Task<bool> try_load(Wal& wal, aio::FileIOContext& ctx, U64 expected_page_size) {
        assert_true(!os::is_zero_handle(wal.file), "wal::try_load requires valid file handle");

        os::FileStats stats = os::file_get_stats(wal.file);
        if (stats.byte_count < sizeof(Header)) {
            co_return false;
        }

        Header h{};
        co_await aio::file_read(ctx, wal.file, Rng1U64{.start = 0, .end = sizeof(Header)}, &h);

        bool legacy = h.version == LEGACY_VERSION;
        if (h.magic != MAGIC || (h.version != CURRENT_VERSION && !legacy) || h.page_size != expected_page_size) {
            co_return false;
        }
        if (legacy) {
            h.reserved   = 0;
            h.generation = 0;
        }

        wal.header      = h;
        wal.frame_count = 0;

        U64 stride         = frame_stride(wal);
        U64 frames_on_disk = (stats.byte_count - sizeof(Header)) / stride;

        threads::Scope sc  = threads::scratch();
        U8*            buf = arena::push_array_no_zero<U8>(*sc.arena, stride);

        for (U64 frame_idx = 0; frame_idx < frames_on_disk; frame_idx++) {
            U64 offset = frame_offset(wal, frame_idx);
            co_await aio::file_read(ctx, wal.file, Rng1U64{.start = offset, .end = offset + stride}, buf);

            Frame frame{};
            os::memory_copy(&frame, buf, sizeof(Frame));
            const U8* data      = buf + sizeof(Frame);
            U64       data_size = frame_data_size(wal, frame.page_idx);
            if (frame.checksum != frame_checksum(h.salt, frame_idx, frame.page_idx, frame.flags, data, data_size)) {
                break;
            }
            if (frame.flags & FRAME_FLAG_COMMIT) {
                wal.frame_count = frame_idx + 1;
            }
        }

        co_return true;
    }

    static coroutine::Task<> write_frames(Wal& wal, aio::FileIOContext& ctx, TArrayView<const PageWrite> page_writes, bool commit) {
        assert_true(!os::is_zero_handle(wal.file), "wal: writing frames requires valid file handle");
        assert_true(page_writes.length <= MAX_U64 - wal.frame_count, "wal: frame_count would overflow");

        U64 base_frame_idx = wal.frame_count;

        // @note this uses a uniform stride, not one matching each frame's actual length
        U64 stride = frame_stride(wal);
        os::file_resize_zero(wal.file, frame_offset(wal, base_frame_idx + page_writes.length));

        U64 wal_offset         = frame_offset(wal, base_frame_idx);
        U64 frame_buffer_bytes = page_writes.length * stride;

        // @note heap, not scratch: the write suspends while other transactions run
        UniquePtr<U8> frame_storage{os::allocate(frame_buffer_bytes)};
        U8*           frame_buffer = frame_storage.ptr;

        for (U64 write_idx = 0; write_idx < page_writes.length; write_idx++) {
            const auto& page_write    = page_writes[write_idx];
            U64         buffer_offset = write_idx * stride;
            U64         data_size     = frame_data_size(wal, page_write.page_idx);
            U64         flags         = commit && write_idx + 1 == page_writes.length ? FRAME_FLAG_COMMIT : 0;

            Frame frame{
                .page_idx = page_write.page_idx,
                .flags    = flags,
                .checksum = frame_checksum(wal.header.salt, base_frame_idx + write_idx, page_write.page_idx, flags, page_write.data, data_size),
            };
            os::memory_copy(frame_buffer + buffer_offset, &frame, sizeof(Frame));
            os::memory_copy(frame_buffer + buffer_offset + sizeof(Frame), page_write.data, data_size);
            os::memory_zero(frame_buffer + buffer_offset + sizeof(Frame) + data_size, wal.header.page_size - data_size);
        }

        co_await aio::file_write(ctx, wal.file, Rng1U64{.start = wal_offset, .end = wal_offset + frame_buffer_bytes}, frame_buffer);

        wal.frame_count += page_writes.length;
    }

    coroutine::Task<> append_frames(Wal& wal, aio::FileIOContext& ctx, TArrayView<const PageWrite> page_writes) {
        if (page_writes.length == 0) {
            co_return;
        }
        co_await write_frames(wal, ctx, page_writes, false);
    }

    coroutine::Task<> commit(Wal& wal, aio::FileIOContext& ctx, TArrayView<const PageWrite> page_writes) {
        assert_true(page_writes.length > 0, "wal::commit: nothing to commit");
        co_await write_frames(wal, ctx, page_writes, true);
        co_await aio::file_sync(ctx, wal.file);
    }

    coroutine::Task<> read_frame(Wal& wal, aio::FileIOContext& ctx, U64 frame_idx, Frame& frame_out, U8* data_out) {
        assert_true(!os::is_zero_handle(wal.file), "wal::read_frame requires valid file handle");
        assert_true(frame_idx < wal.frame_count, "wal frame index out of range");

        U64 offset = frame_offset(wal, frame_idx);
        // @note a reset can rotate the salt while this read is in flight
        U64 salt = wal.header.salt;

        co_await aio::file_read(
            ctx,
            wal.file,
            Rng1U64{.start = offset, .end = offset + sizeof(Frame)},
            reinterpret_cast<U8*>(&frame_out)
        );

        U64 data_size = frame_data_size(wal, frame_out.page_idx);

        co_await aio::file_read(
            ctx,
            wal.file,
            Rng1U64{.start = offset + sizeof(Frame), .end = offset + sizeof(Frame) + data_size},
            data_out
        );

        U64 expected = frame_checksum(salt, frame_idx, frame_out.page_idx, frame_out.flags, data_out, data_size);
        assert_true(frame_out.checksum == expected, "WAL frame checksum mismatch");
    }

    coroutine::Task<> reset(Wal& wal, aio::FileIOContext& ctx, U32 generation) {
        assert_true(!os::is_zero_handle(wal.file), "wal::reset requires valid file handle");

        wal.header.version    = CURRENT_VERSION;
        wal.header.generation = generation;
        wal.header.salt       = next_salt(wal.header.salt);
        wal.frame_count       = 0;
        co_await write_header(wal, ctx);
    }
}
