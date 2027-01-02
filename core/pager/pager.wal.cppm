export module plexdb.pager.wal;

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.coroutine;

import plexdb.pager.types;

export namespace plexdb::wal {
    constexpr Array<U8, 8> MAGIC{'p', 'X', 'W', 'A', 'L', 1, 0, 0};
    constexpr Array<U8, 2> CURRENT_VERSION{0, 7};

    constexpr U32 RECORD_FLAG_COMMIT = 1;

    // blocks are page_size bytes; blocks 0 and 1 hold the two header copies
    constexpr U64 HEADER_SLOTS       = 2;
    constexpr U64 FIRST_RECORD_BLOCK = HEADER_SLOTS;

    struct Header {
        Array<U8, sizeof(MAGIC)>           magic;
        Array<U8, sizeof(CURRENT_VERSION)> version;
        Array<U8, 6>                       reserved;
        U64                                page_size;
        U64                                database_id; // as in the db file's header
        U64                                salt;        // rotated on every reset; records with another salt are not part of the log
        // increases on every reset: the valid copy with the larger one is current, and of two WAL
        // files the one with the lower replays first
        U64 generation;
        S64 timestamp; // newest when written
        U64 checksum;  // xxh64 over the fields above
    };

    struct RecordHeader {
        U64 salt; // generation the record belongs to, and the checksum seed
        U64 generation;
        U64 seq;          // record number within the generation, from 0
        U64 group_seq;    // seq of the first record written since the previous sync
        U32 page_count;   // descriptors
        U32 change_bytes; // following the descriptors
        U32 frame_count;  // data blocks following the header blocks
        U32 flags;        // RECORD_FLAG_COMMIT makes this record and the uncommitted ones before it durable
        S64 timestamp;    // newest when written
        U64 checksum;     // xxh64(seed = salt) over its block, the fields above and the descriptors
    };

    struct Descriptor {
        U64 page_idx;
        U64 change_bytes; // 0: the next data block holds the whole page
        U64 checksum;     // xxh64(seed = salt) over the block's index or the changes' file offset, page_idx and the bytes
    };

    // The changes of a page are extents, each followed by its bytes.
    struct Extent {
        U32 offset;
        U32 length;
    };

    struct FrameRef {
        U64 block;
        U64 checksum;
    };

    struct ChangesRef {
        U64 offset; // in the file
        U64 byte_count;
        U64 checksum;
    };

    // A page as the log holds it: a frame, and the changes committed after it, oldest first.
    // @invariant the first time a generation logs a page it is a frame, so the page can be restored
    // whatever a checkpoint left of it in the db file
    struct LoggedPage {
        FrameRef                 frame;
        DynamicArray<ChangesRef> changes;
        U64                      change_bytes = 0;
    };

    // reading a page reads its frame and each of its changes, so after this many it gets a frame again
    constexpr U64 MAX_CHANGES             = 32;
    constexpr U64 MAX_CHANGE_BYTES_FACTOR = 4; // times the page size

    // Growth policy. The file is preallocated and zero-filled, and only ever overwritten in place,
    // so syncing a commit writes data blocks only, never file metadata. A record that does not fit
    // doubles the file; a reset shrinks it again after a generation that used little of it.
    struct Sizing {
        U64 initial_bytes = 4_mb;
    };

    // WAL file layout (one block = page_size bytes):
    //   [Header copy 0][Header copy 1]
    //   [record header blocks: RecordHeader, Descriptor * n, changes, zero padded][data blocks] ...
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
        S64 timestamp       = 0; // newest in the header and the committed records

        struct Written {
            U64        page_idx;
            FrameRef   frame;
            ChangesRef changes; // no bytes when it is a frame
        };

        DynamicTaggedMap<U64, LoggedPage> wal_index = {}; // committed, by page_idx
        DynamicArray<Written>             pending   = {}; // not committed, in order
    };

    enum class LoadResult : U8 {
        Loaded,
        Empty,       // empty or all-zero file
        Unsupported, // a WAL written by another format version
        Corrupt,     // durable records or the current header are damaged
    };

    // replaces the file's contents with an empty WAL of `sizing.initial_bytes`
    coroutine::Task<> create(Wal& wal, aio::FileIOContext& ctx, U64 page_size, U64 database_id, U64 generation = 1);

    // reads the header and the committed records into wal_index
    coroutine::Task<LoadResult> load(Wal& wal, aio::FileIOContext& ctx, U64 expected_page_size);

    // of a record of whole pages
    U64 record_blocks(U64 page_size, U64 frame_count);

    struct PageWrite {
        U64       page_idx;
        const U8* data;
        // the page as last committed, or nullptr to log the whole page
        const U8* committed = nullptr;
    };

    // writes frames that are not yet committed; a later commit makes them durable with it
    coroutine::Task<> append_frames(Wal& wal, aio::FileIOContext& ctx, TArrayView<const PageWrite> pages);

    // writes frames, the last record marked as a commit, syncs, and adds them to wal_index
    coroutine::Task<> commit(Wal& wal, aio::FileIOContext& ctx, TArrayView<const PageWrite> pages, S64 timestamp);

    // @note data_out must hold page_size bytes
    coroutine::Task<> read_page(Wal& wal, aio::FileIOContext& ctx, U64 page_idx, LoggedPage page, U8* data_out);

    // discards all records by rotating the salt and moving to `generation`, which must be larger
    coroutine::Task<> reset(Wal& wal, aio::FileIOContext& ctx, U64 generation, S64 timestamp);
}

export namespace plexdb {
    using Wal = wal::Wal;
}
