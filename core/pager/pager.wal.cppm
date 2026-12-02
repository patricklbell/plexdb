export module plexdb.pager.wal;

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.coroutine;

import plexdb.pager.types;

export namespace plexdb::wal {
    constexpr Array<U8, 8> MAGIC{'p', 'X', 'W', 'A', 'L', 1, 0, 0};
    constexpr Array<U8, 2> CURRENT_VERSION{0, 3};
    constexpr Array<U8, 2> LEGACY_VERSION{0, 2}; // same layout, generation unset

    constexpr U64 FRAME_FLAG_COMMIT = 1;

    struct Header {
        Array<U8, sizeof(MAGIC)>           magic;
        Array<U8, sizeof(CURRENT_VERSION)> version;
        U16                                reserved;
        U32                                generation; // replay order between segments; wraps, see generation_precedes
        U64                                page_size;
        U64                                salt; // rotated on every reset; frames from an older salt are invalid
    };
    static_assert(sizeof(Header) == 32, "WAL header layout");

    inline bool generation_precedes(U32 a, U32 b) {
        return S32(a - b) < 0;
    }

    struct Frame {
        U64 page_idx; // MAX_U64 = pager header frame
        U64 flags;    // FRAME_FLAG_COMMIT on the last frame of a transaction
        U64 checksum; // xxh64(seed = salt) over frame_idx, page_idx, flags, data
    };

    // WAL file layout:
    //   [Header]
    //   [Frame][data] * n   (each frame is sizeof(Frame) + page_size bytes)
    //
    // A transaction is durable once its frames, the last carrying FRAME_FLAG_COMMIT, are written
    // and fsynced. Recovery scans frames from 0, stops at the first frame whose checksum does not
    // match, and keeps everything up to the last commit frame before it.
    //
    // @note each salt generation is written once, sequentially from frame 0, by a single process;
    // opening an existing WAL therefore always resets it (see pager recovery) so that stale but
    // checksum-valid frames from a crashed generation can never follow newer frames.
    struct Wal {
        os::Handle           file        = os::zero_handle();
        Header               header      = {};
        U64                  frame_count = 0; // frames written in this generation (committed or not)
        DynamicMap<U64, U64> wal_index;       // page_idx → latest frame_idx; MAX_U64 = header frame

        Wal() = default;
        explicit Wal(os::Handle file);
        explicit Wal(os::Handle file, const Header& header);
        Wal(Wal&&) noexcept;
        Wal& operator=(Wal&&) noexcept;
        ~Wal();

        Wal(const Wal&)            = delete;
        Wal& operator=(const Wal&) = delete;

        operator bool() const {
            return !os::is_zero_handle(this->file);
        }
    };

    coroutine::Task<Header> create(aio::FileIOContext& ctx, os::Handle file, U64 page_size, U32 generation = 0);

    // validates the header and sets frame_count to the committed prefix found by scanning
    coroutine::Task<bool> try_load(Wal& wal, aio::FileIOContext& ctx, U64 expected_page_size);

    // @note setting page_idx to MAX_U64 writes to the header frame
    struct PageWrite {
        U64       page_idx;
        const U8* data;
    };

    // writes frames that are not yet committed; a later commit makes them durable with it
    coroutine::Task<> append_frames(Wal& wal, aio::FileIOContext& ctx, TArrayView<const PageWrite> pages);

    // writes frames with the last marked as a commit and makes them durable
    coroutine::Task<> commit(Wal& wal, aio::FileIOContext& ctx, TArrayView<const PageWrite> pages);

    coroutine::Task<> read_frame(Wal& wal, aio::FileIOContext& ctx, U64 frame_idx, Frame& frame_out, U8* data_out);

    // discards all frames by rotating the salt
    coroutine::Task<> reset(Wal& wal, aio::FileIOContext& ctx, U32 generation);
}

export namespace plexdb {
    using Wal = wal::Wal;
}
