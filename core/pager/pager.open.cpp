module;
#include <plexdb/macros/macros.h>
#include <coroutine>

static_assert(PLEXDB_ARCH_LITTLE_ENDIAN, "storage format assumes little-endian byte order");

module plexdb.pager;

import :internal;

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.coroutine;
import plexdb.pager.wal;
import plexdb.pager.types;

namespace plexdb::pager {
    // writes page 0 and the extent of an empty database
    static coroutine::Task<> format(Storage& storage, U64 page_size) {
        assert_true(sizeof(Header) <= page_size, "header does not fit in page 0");
        Header header{
            .magic     = HEADER_MAGIC,
            .version   = HEADER_CURRENT_VERSION,
            .page_size = page_size,
        };
        U64 extent = FIRST_BITSET_PAGE;

        aio::file_resize(*storage.io, storage.db, extent * page_size);
        co_await aio::file_write(*storage.io, storage.db, Rng1U64{.start = 0, .end = sizeof(header)}, &header);
        U64 extent_offset = EXTENT_PAGE * page_size;
        co_await aio::file_write(*storage.io, storage.db, Rng1U64{.start = extent_offset, .end = extent_offset + sizeof(extent)}, &extent);
        // @note recovery reads this header before replaying the WAL
        co_await aio::file_sync(*storage.io, storage.db);
        storage.page_size = page_size;

        // @note the inactive WAL's generation is always ahead of the active one's
        co_await wal::create(storage.wals[0], *storage.io, page_size, 1);
        if (wal::has_file(storage.wals[1])) {
            co_await wal::create(storage.wals[1], *storage.io, page_size, 2);
        }
        storage.active = 0;
    }

    static coroutine::Task<> read_header(Storage& storage) {
        Header header;
        co_await aio::file_read(*storage.io, storage.db, Rng1U64{.start = 0, .end = sizeof(header)}, &header);
        assert_true_always(header.magic == HEADER_MAGIC, "not a plexdb database file");
        assert_true_always(header.version == HEADER_CURRENT_VERSION, "database was written by a build with another file format");
        storage.page_size = header.page_size;
    }

    static coroutine::Task<> replay(Storage& storage, Wal& wal) {
        UniquePtr<U8> buf{os::allocate(storage.page_size)};
        for (auto& pair : wal.wal_index) {
            co_await wal::read_frame(wal, *storage.io, pair.first, pair.second, buf.ptr);
            U64 db_start = storage.page_size * pair.first;
            co_await aio::file_write(*storage.io, storage.db, Rng1U64{.start = db_start, .end = db_start + storage.page_size}, buf.ptr);
        }
    }

    static coroutine::Task<> recover(Storage& storage) {
        aio::FileIOContext& io        = *storage.io;
        U32                 wal_count = 1 + U32(wal::has_file(storage.wals[1]));
        bool                loaded[2] = {};
        for (U32 w = 0; w < wal_count; w++) {
            wal::LoadResult res = co_await wal::load(storage.wals[w], io, storage.page_size);
            assert_true_always(res != wal::LoadResult::Unsupported, "WAL was written by another format version: checkpoint it with the build that wrote it, or delete it if the database was shut down cleanly");
            assert_true_always(res != wal::LoadResult::Corrupt, "WAL is corrupt: committed records or its current header were damaged after they were written");
            loaded[w] = res == wal::LoadResult::Loaded;
        }
        // @note each reset moves a file past both files' generations, so two never share one
        assert_true_always(!(loaded[0] && loaded[1] && storage.wals[0].header.generation == storage.wals[1].header.generation), "WAL is corrupt: both WAL files have the same generation");

        // lower generation first: the newer file's frames overwrite it; a file still to create is last
        bool second_first = wal_count == 2 && loaded[1] && (!loaded[0] || storage.wals[1].header.generation < storage.wals[0].header.generation);
        U32  first        = U32(second_first);
        U32  order[2]     = {first, 1 - first};
        bool replayed     = false;
        U64  newest       = 0;
        for (U32 i = 0; i < wal_count; i++) {
            Wal& wal = storage.wals[order[i]];
            if (!loaded[order[i]]) {
                continue;
            }
            newest = max(newest, wal.header.generation);
            if (length(wal.wal_index) > 0) {
                co_await replay(storage, wal);
                replayed = true;
            }
        }
        if (replayed) {
            co_await aio::file_sync(io, storage.db);
        }

        // @note always reset, even with nothing committed, so a new generation never follows stale
        // records; older first, so a crash in between cannot leave it to replay over the newer one
        U64 generation = newest;
        for (U32 i = 0; i < wal_count; i++) {
            Wal& wal = storage.wals[order[i]];
            if (loaded[order[i]]) {
                co_await wal::reset(wal, io, ++generation);
            } else {
                co_await wal::create(wal, io, storage.page_size, ++generation);
            }
        }
        storage.active = order[0];
    }

    // @note after recovery, so the db file holds the newest committed extent
    coroutine::Task<> load_extent(Storage& storage, WriteState& writer) {
        U64 offset = EXTENT_PAGE * storage.page_size;
        co_await aio::file_read(*storage.io, storage.db, Rng1U64{.start = offset, .end = offset + sizeof(U64)}, &writer.extent);
        assert_true_always(writer.extent >= FIRST_BITSET_PAGE, "database extent is damaged");
        aio::file_resize(*storage.io, storage.db, writer.extent * storage.page_size);
    }

    coroutine::Task<bool> open(Pager& p, aio::FileIOContext& io, PagerFiles files, Config config) {
        assert_true(p.storage.io == nullptr, "pager opened twice");
        wal::Sizing sizing = {.initial_bytes = config.wal_initial_bytes};
        p.config           = config;
        p.storage.io       = &io;
        p.storage.db       = files.db;
        p.storage.wals[0]  = Wal{.file = files.wal[0], .sizing = sizing};
        p.storage.wals[1]  = Wal{.file = files.wal[1], .sizing = sizing};

        bool created = aio::file_size(io, files.db) == 0;
        if (created) {
            co_await format(p.storage, config.page_size);
        } else {
            co_await read_header(p.storage);
            co_await recover(p.storage);
        }
        co_await load_extent(p.storage, p.writer);
        p.versions.page_size = p.storage.page_size;
        p.versions.limit     = config.page_cache_pages;
        co_return created;
    }

    coroutine::Task<> close(Pager& p) {
        assert_true(p.storage.io != nullptr, "pager closed without being opened");
        if (p.writer.lock.held) {
            rollback_transaction(p);
        }
        // @note the flusher may start a background checkpoint, so it is joined first
        co_await coroutine::join(p.commits.flusher);
        co_await coroutine::join(p.checkpoint.job);
        while (p.checkpoint.in_progress) {
            co_await coroutine::wait(p.checkpoint.done_waiters);
        }
        assert_true(p.readers.active.length == 0, "pager closed with read transactions active");
        free_all(p.versions, p.writer);
        p.storage.io = nullptr;
    }

    Pager::~Pager() {
        assert_true(storage.io == nullptr, "pager destroyed without close()");
    }
}
