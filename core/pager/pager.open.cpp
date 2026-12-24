module;
#include <plexdb/macros/macros.h>
#include <coroutine>

static_assert(PLEXDB_ARCH_LITTLE_ENDIAN, "storage format assumes little-endian byte order");

module plexdb.pager;

import :internal;

import plexdb.base;
import plexdb.os;
import plexdb.sort;
import plexdb.aio;
import plexdb.coroutine;
import plexdb.pager.wal;
import plexdb.pager.types;
import xxhash;

namespace plexdb::pager {
    static U64 header_checksum(const Header& h) {
        XXHash64 x{0};
        x.add(&h.magic, sizeof(h.magic));
        x.add(&h.version, sizeof(h.version));
        x.add(&h.page_size, sizeof(h.page_size));
        x.add(&h.database_id, sizeof(h.database_id));
        x.add(&h.wal_count, sizeof(h.wal_count));
        return x.hash();
    }

    Extent make_extent(U64 page_count) {
        return {.page_count = page_count, .checksum = XXHash64::hash(&page_count, sizeof(page_count), 0)};
    }

    coroutine::Task<U64> read_extent(Storage& storage) {
        Extent extent;
        U64    offset = EXTENT_PAGE * storage.page_size;
        co_await aio::file_read(*storage.io, storage.db, Rng1U64{.start = offset, .end = offset + sizeof(extent)}, &extent);
        assert_true_always(extent.checksum == make_extent(extent.page_count).checksum, "database extent is damaged");
        assert_true(extent.page_count >= FIRST_BITSET_PAGE, "the extent covers the fixed pages");
        co_return extent.page_count;
    }

    // Creates the database's files. A crash at any point leaves either a valid header, and then
    // everything it describes is durable, or files that creation_interrupted() recognises.
    static coroutine::Task<> format(Storage& storage, U64 page_size) {
        assert_true(sizeof(Header) <= page_size && sizeof(Extent) <= page_size, "a page is too small for its fixed contents");
        aio::FileIOContext& io = *storage.io;
        Header              header{
                         .magic       = HEADER_MAGIC,
                         .version     = HEADER_CURRENT_VERSION,
                         .page_size   = page_size,
                         .database_id = 0,
                         .wal_count   = storage.wals.cap,
                         .checksum    = 0,
        };
        os::random_bytes(reinterpret_cast<U8*>(&header.database_id), sizeof(header.database_id));
        header.checksum   = header_checksum(header);
        storage.page_size = page_size;
        storage.active    = 0;

        // @note empty until every WAL is durable, so a db file with content always has whole WALs
        aio::file_resize(io, storage.db, 0);
        co_await aio::file_sync(io, storage.db);
        U64 generation = 0;
        co_await coroutine::when_all(TArrayView<Wal, U64>(storage.wals), [&](Wal& wal) {
            return wal::create(wal, io, page_size, header.database_id, ++generation);
        });

        Extent extent        = make_extent(FIRST_BITSET_PAGE);
        U64    extent_offset = EXTENT_PAGE * page_size;
        aio::file_resize(io, storage.db, extent.page_count * page_size);
        co_await aio::file_write(io, storage.db, Rng1U64{.start = extent_offset, .end = extent_offset + sizeof(extent)}, &extent);
        co_await aio::file_sync(io, storage.db);

        co_await aio::file_write(io, storage.db, Rng1U64{.start = 0, .end = sizeof(header)}, &header);
        co_await aio::file_sync(io, storage.db);
    }

    // Whether a format() stopped before its header was whole. Nothing is committed before then, so
    // the WAL files are exactly as it created them.
    static coroutine::Task<bool> creation_interrupted(Storage& storage, U64 page_size) {
        if (aio::file_size(*storage.io, storage.db) > FIRST_BITSET_PAGE * page_size) {
            co_return false;
        }
        for (U64 i = 0; i < storage.wals.cap; i++) {
            Wal& wal = storage.wals[i];
            if (co_await wal::load(wal, *storage.io, page_size) != wal::LoadResult::Loaded) {
                co_return false;
            }
            bool as_created = wal.header.generation == i + 1 && wal.next_seq == 0;
            if (!as_created || wal.header.database_id != storage.wals[0].header.database_id) {
                co_return false;
            }
        }
        co_return true;
    }

    // @note zeroed past the end of a shorter file
    static coroutine::Task<Header> read_header(Storage& storage) {
        Header header{};
        U64    byte_count = min(aio::file_size(*storage.io, storage.db), U64(sizeof(header)));
        co_await aio::file_read(*storage.io, storage.db, Rng1U64{.start = 0, .end = byte_count}, &header);
        co_return header;
    }

    static bool header_valid(const Header& header) {
        return header.magic == HEADER_MAGIC && header.version == HEADER_CURRENT_VERSION && header.checksum == header_checksum(header);
    }

    static void require_header(const Header& header, U64 wal_count) {
        assert_true_always(header.magic == HEADER_MAGIC, "not a plexdb database file");
        assert_true_always(header.version == HEADER_CURRENT_VERSION, "database was written by a build with another file format");
        assert_true_always(header_valid(header), "database header is damaged");
        assert_true_always(header.wal_count == wal_count, "database was created with another number of WAL files");
    }

    static coroutine::Task<> replay(Storage& storage, Wal& wal) {
        UniquePtr<U8> buf{os::allocate(storage.page_size)};
        for (auto& pair : wal.wal_index) {
            co_await wal::read_frame(wal, *storage.io, pair.first, pair.second, buf.ptr);
            U64 db_start = storage.page_size * pair.first;
            co_await aio::file_write(*storage.io, storage.db, Rng1U64{.start = db_start, .end = db_start + storage.page_size}, buf.ptr);
        }
    }

    static coroutine::Task<> load_wal(Storage& storage, U64 database_id, Wal& wal) {
        wal::LoadResult res = co_await wal::load(wal, *storage.io, storage.page_size);
        assert_true_always(res != wal::LoadResult::Empty, "a WAL file of this database is missing or empty: it may have held committed transactions");
        assert_true_always(res != wal::LoadResult::Unsupported, "WAL was written by a build with another file format");
        assert_true_always(res != wal::LoadResult::Corrupt, "WAL is corrupt: committed records or its current header were damaged after they were written");
        assert_true_always(wal.header.database_id == database_id, "WAL file belongs to another database");
    }

    static coroutine::Task<> recover(Storage& storage, U64 database_id) {
        aio::FileIOContext& io = *storage.io;
        co_await coroutine::when_all(TArrayView<Wal, U64>(storage.wals), [&](Wal& wal) { return load_wal(storage, database_id, wal); });

        // lowest generation first, so newer frames overwrite older
        CappedArray<U32, MAX_WAL_FILE_COUNT> order;
        for (U32 wal_idx = 0; wal_idx < storage.wals.cap; wal_idx++) {
            push_back(order, wal_idx);
        }
        sort::sort(TArrayView<U32, U64>(order), [&](U32 a, U32 b) {
            return storage.wals[a].header.generation < storage.wals[b].header.generation;
        });

        bool needs_sync = false;
        for (U32 i = 0; i < order.cap; i++) {
            Wal& wal = storage.wals[order[i]];
            // @note each reset moves a file past every file's generation, so two never share one
            assert_true_always(
                i == 0 || storage.wals[order[i - 1]].header.generation != wal.header.generation,
                "WAL is corrupt: two WAL files have the same generation"
            );
            if (length(wal.wal_index) > 0) {
                co_await replay(storage, wal);
                needs_sync = true;
            }
        }
        if (needs_sync) {
            co_await aio::file_sync(io, storage.db);
        }

        // @note always reset, even with nothing committed, so a new generation never follows stale
        // records; oldest first, so a crash in between cannot leave it to replay over a newer one
        for (U32 wal_idx : order) {
            co_await wal::reset(storage.wals[wal_idx], io, next_generation(storage));
        }
        storage.active = order[0];
    }

    coroutine::Task<bool> open(Pager& p, aio::FileIOContext& io, PagerOptions options) {
        assert_true(p.storage.io == nullptr, "pager opened twice");
        assert_true_always(options.wal.cap > 0, "a pager needs at least one WAL file");
        const Config& config = options.config;
        wal::Sizing   sizing = {.initial_bytes = config.wal_initial_bytes};
        p.config             = config;
        p.storage.io         = &io;
        p.storage.db         = options.db;
        for (os::Handle wal : options.wal) {
            emplace_back(p.storage.wals, Wal{.file = wal, .sizing = sizing});
        }

        bool   created = aio::file_size(io, options.db) == 0;
        Header header{};
        if (!created) {
            header  = co_await read_header(p.storage);
            created = !header_valid(header) && co_await creation_interrupted(p.storage, config.page_size);
        }
        if (created) {
            co_await format(p.storage, config.page_size);
        } else {
            require_header(header, p.storage.wals.cap);
            p.storage.page_size = header.page_size;
            // @note an earlier process may have stopped before its sync
            co_await aio::file_sync(io, options.db);
            co_await recover(p.storage, header.database_id);
        }
        // after recovery, so the db file holds the newest committed extent
        p.writer.extent = co_await read_extent(p.storage);
        aio::file_resize(io, options.db, p.writer.extent * p.storage.page_size);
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
