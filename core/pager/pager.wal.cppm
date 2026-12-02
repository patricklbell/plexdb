export module plexdb.pager.wal;

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.coroutine;

import plexdb.pager.types;

export namespace plexdb::wal {
    constexpr Array<U8, 8> MAGIC{'p', 'X', 'W', 'A', 'L', 1, 0, 0};
    constexpr Array<U8, 2> CURRENT_VERSION{0, 3};

    constexpr U64 RECORD_FLAG_COMMIT = 1;

    // blocks are page_size bytes; blocks 0 and 1 hold the two header copies
    constexpr U64 HEADER_SLOTS       = 2;
    constexpr U64 FIRST_RECORD_BLOCK = HEADER_SLOTS;

    struct Header {
        Array<U8, sizeof(MAGIC)>           magic;
        Array<U8, sizeof(CURRENT_VERSION)> version;
        Array<U8, 6>                       reserved;
        U64                                page_size;
        U64                                salt;       // rotated on every reset; records with another salt are not part of the log
        U64                                generation; // incremented on every reset; the valid copy with the larger one is current
        U64                                checksum;   // xxh64 over the fields above
    };

    struct RecordHeader {
        U64 salt; // generation the record belongs to, and the checksum seed
        U64 generation;
        U64 seq;         // record number within the generation, from 0
        U64 group_seq;   // seq of the first record written since the previous sync
        U64 frame_count; // data blocks following the header blocks
        U64 flags;       // RECORD_FLAG_COMMIT makes this record and the uncommitted ones before it durable
        U64 checksum;    // xxh64(seed = salt) over its block, the fields above and the descriptors
    };

    struct Descriptor {
        U64 page_idx; // MAX_U64 = pager header
        U64 checksum; // xxh64(seed = salt) over its data block's index, page_idx and the whole block
    };

    struct FrameRef {
        U64 block;
        U64 checksum;
    };

    // Growth policy. The file is preallocated and zero-filled, and only ever overwritten in place,
    // so syncing a commit writes data blocks only, never file metadata.
    struct Sizing {
        U64 initial_bytes = 4_mb;
        U64 max_bytes     = 64_mb; // doubles up to this; a writer that would pass it checkpoints first
    };

    // WAL file layout (one block = page_size bytes):
    //   [Header copy 0][Header copy 1]
    //   [record header blocks: RecordHeader, Descriptor * n, zero padded][n data blocks] ...
    //
    // A commit writes one record and syncs once. Recovery scans records from FIRST_RECORD_BLOCK
    // and keeps everything up to the last commit record before the first invalid one. An invalid
    // record is a torn tail when nothing after it was written in a later sync group; if a later
    // group's record is valid, a record that was already durable has been damaged, and loading
    // reports corruption rather than silently dropping committed transactions.
    //
    // A reset rotates the salt and writes the header copy not in use, so a torn header write
    // leaves the previous copy intact. A generation is written once, sequentially, by one process.
    struct Wal {
        os::Handle file        = os::zero_handle();
        Sizing     sizing      = {};
        Header     header      = {};
        U64        header_slot = 0;

        U64 capacity_blocks = 0; // preallocated and zero-filled
        U64 end_block       = FIRST_RECORD_BLOCK;
        U64 next_seq        = 0;
        U64 group_seq       = 0;
        U64 frame_count     = 0; // frames written in this generation (committed or not)

        DynamicMap<U64, FrameRef> wal_index; // page_idx → latest committed frame; MAX_U64 = pager header
        DynamicMap<U64, FrameRef> pending;   // written, not yet committed

        Wal() = default;
        explicit Wal(os::Handle file, Sizing sizing = {});
        Wal(Wal&&) noexcept;
        Wal& operator=(Wal&&) noexcept;
        ~Wal();

        Wal(const Wal&)            = delete;
        Wal& operator=(const Wal&) = delete;

        operator bool() const {
            return !os::is_zero_handle(this->file);
        }
    };

    enum class LoadResult : U8 {
        Loaded,
        Empty,       // no WAL yet (empty or all-zero file)
        Unsupported, // a WAL written by another format version
        Corrupt,     // durable records or the current header are damaged
    };

    // replaces the file's contents with an empty WAL of `sizing.initial_bytes`
    coroutine::Task<> create(Wal& wal, aio::FileIOContext& ctx, U64 page_size);

    // reads the header and the committed records into wal_index
    coroutine::Task<LoadResult> load(Wal& wal, aio::FileIOContext& ctx, U64 expected_page_size);

    U64 record_blocks(U64 page_size, U64 frame_count);

    // makes room for a record of `frame_count` frames, doubling the file up to sizing.max_bytes
    // (and past it with allow_past_max); false if that would pass the maximum
    coroutine::Task<bool> reserve(Wal& wal, aio::FileIOContext& ctx, U64 frame_count, bool allow_past_max);

    // @note setting page_idx to MAX_U64 writes to the header frame
    struct PageWrite {
        U64       page_idx;
        const U8* data;
    };

    // writes frames that are not yet committed; a later commit makes them durable with it
    coroutine::Task<> append_frames(Wal& wal, aio::FileIOContext& ctx, TArrayView<const PageWrite> pages);

    // writes frames, the last record marked as a commit, syncs, and adds them to wal_index
    coroutine::Task<> commit(Wal& wal, aio::FileIOContext& ctx, TArrayView<const PageWrite> pages);

    // @note data_out must hold page_size bytes
    coroutine::Task<> read_frame(Wal& wal, aio::FileIOContext& ctx, U64 page_idx, FrameRef ref, U8* data_out);

    // discards all records by rotating the salt
    coroutine::Task<> reset(Wal& wal, aio::FileIOContext& ctx);
}

export namespace plexdb {
    using Wal = wal::Wal;
}
