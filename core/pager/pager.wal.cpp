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

import plexdb.pager.types;

namespace plexdb::wal {
    static constexpr U64 HEADER_FRAME_IDX = MAX_U64;

    static U64 frame_checksum(U64 salt, U64 page_idx, const U8* data) {
        U64 data_word = 0;
        os::memory_copy(&data_word, data, sizeof(U64));
        return salt ^ page_idx ^ data_word;
    }

    static U64 frame_offset(const Wal& wal, U64 frame_idx) {
        return sizeof(Header) + frame_idx * (sizeof(Frame) + wal.header.page_size);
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
        , wal_index(move(other.wal_index)) {
        other.file = os::zero_handle();
    }

    Wal& Wal::operator=(Wal&& other) noexcept {
        if (this != &other) {
            this->file      = other.file;
            this->header    = other.header;
            this->wal_index = move(other.wal_index);
            other.file      = os::zero_handle();
        }
        return *this;
    }

    Wal::~Wal() {
    }

    coroutine::Task<Header> create(aio::FileIOContext& ctx, os::Handle file, U64 page_size) {
        assert_true(!os::is_zero_handle(file), "wal::create requires valid file handle");

        Header header{
            .magic       = MAGIC,
            .version     = CURRENT_VERSION,
            .page_size   = page_size,
            .salt        = static_cast<U64>(os::monotonic_us()) ^ file.u64[0],
            .frame_count = 0,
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

        if (h.magic != MAGIC) {
            co_return false;
        }
        if (h.page_size != expected_page_size) {
            co_return false;
        }

        wal.header = h;
        co_return true;
    }

    coroutine::Task<> append_frames(Wal& wal, aio::FileIOContext& ctx, TArrayView<const PageWrite> page_writes) {
        assert_true(!os::is_zero_handle(wal.file), "wal::append_frames requires valid file handle");
        if (page_writes.length == 0) {
            co_return;
        }
        assert_true(page_writes.length <= MAX_U64 - wal.header.frame_count, "wal::append_frames: frame_count would overflow");

        U64 base_frame_idx = wal.header.frame_count;

        // @note this uses a uniform stride, not one matching each frame's actual length
        U64 stride = sizeof(Frame) + wal.header.page_size;
        os::file_resize_zero(wal.file, frame_offset(wal, base_frame_idx + page_writes.length));

        U64 wal_offset         = frame_offset(wal, base_frame_idx);
        U64 frame_buffer_bytes = page_writes.length * stride;

        threads::Scope sc           = threads::scratch();
        U8*            frame_buffer = arena::push_array_no_zero<U8>(*sc.arena, frame_buffer_bytes);

        for (U64 write_idx = 0; write_idx < page_writes.length; write_idx++) {
            const auto& page_write    = page_writes[write_idx];
            U64         buffer_offset = write_idx * stride;
            U64         data_size     = page_write.page_idx == HEADER_FRAME_IDX ? sizeof(Header) : wal.header.page_size;

            Frame frame{
                .page_idx = page_write.page_idx,
                .checksum = frame_checksum(wal.header.salt, page_write.page_idx, page_write.data),
            };
            os::memory_copy(frame_buffer + buffer_offset, &frame, sizeof(Frame));
            os::memory_copy(frame_buffer + buffer_offset + sizeof(Frame), page_write.data, data_size);
        }

        co_await aio::file_write(ctx, wal.file, Rng1U64{.start = wal_offset, .end = wal_offset + frame_buffer_bytes}, frame_buffer);

        wal.header.frame_count += page_writes.length;
    }

    coroutine::Task<> commit(Wal& wal, aio::FileIOContext& ctx, U64 frame_count) {
        assert_true(!os::is_zero_handle(wal.file), "wal::commit requires valid file handle");
        assert_true(frame_count > 0 && frame_count <= wal.header.frame_count, "nothing to commit");

        co_await aio::file_sync(ctx, wal.file);
        // @note a copy: frames may be appended (bumping wal.header.frame_count) while this write is in flight
        U64 committed = frame_count;
        co_await aio::file_write(
            ctx,
            wal.file,
            Rng1U64{.start = offsetof(Header, frame_count), .end = offsetof(Header, frame_count) + sizeof(U64)},
            &committed
        );
        co_await aio::file_sync(ctx, wal.file);
    }

    coroutine::Task<> read_frame(Wal& wal, aio::FileIOContext& ctx, U64 frame_idx, Frame& frame_out, U8* data_out) {
        assert_true(!os::is_zero_handle(wal.file), "wal::read_frame requires valid file handle");
        assert_true(frame_idx < wal.header.frame_count, "wal frame index out of range");

        U64 offset    = frame_offset(wal, frame_idx);
        U64 data_size = wal.header.page_size;

        co_await aio::file_read(
            ctx,
            wal.file,
            Rng1U64{.start = offset, .end = offset + sizeof(Frame)},
            reinterpret_cast<U8*>(&frame_out)
        );

        if (frame_out.page_idx == HEADER_FRAME_IDX) {
            data_size = sizeof(Header);
        }

        co_await aio::file_read(
            ctx,
            wal.file,
            Rng1U64{.start = offset + sizeof(Frame), .end = offset + sizeof(Frame) + data_size},
            data_out
        );

        U64 expected = frame_checksum(wal.header.salt, frame_out.page_idx, data_out);
        assert_true(frame_out.checksum == expected, "WAL frame checksum mismatch");
    }

    coroutine::Task<> reset(Wal& wal, aio::FileIOContext& ctx) {
        assert_true(!os::is_zero_handle(wal.file), "wal::reset requires valid file handle");

        wal.header.frame_count = 0;

        co_await aio::file_write(
            ctx,
            wal.file,
            Rng1U64{.start = offsetof(Header, frame_count), .end = offsetof(Header, frame_count) + sizeof(U64)},
            &wal.header.frame_count
        );
        co_await aio::file_sync(ctx, wal.file);
    }
}
