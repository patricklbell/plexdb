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
        os::file_resize_zero(storage.db, 0);
        co_await aio::file_sync(io, storage.db);
        U64 generation = 0;
        co_await coroutine::when_all(TArrayView<Wal, U64>(storage.wals), [&](Wal& wal) {
            return wal::create(wal, io, page_size, header.database_id, ++generation);
        });

        Extent extent        = make_extent(FIRST_BITSET_PAGE);
        U64    extent_offset = EXTENT_PAGE * page_size;
        os::file_resize_zero(storage.db, extent.page_count * page_size);
        co_await aio::file_write(io, storage.db, Rng1U64{.start = extent_offset, .end = extent_offset + sizeof(extent)}, &extent);
        co_await aio::file_sync(io, storage.db);

        co_await aio::file_write(io, storage.db, Rng1U64{.start = 0, .end = sizeof(header)}, &header);
        co_await aio::file_sync(io, storage.db);
    }

    // @note zeroed past the end of a shorter file
    static coroutine::Task<Header> read_header(Storage& storage) {
        Header header{};
        U64    byte_count = min(os::file_get_stats(storage.db).byte_count, U64(sizeof(header)));
        co_await aio::file_read(*storage.io, storage.db, Rng1U64{.start = 0, .end = byte_count}, &header);
        co_return header;
    }

    static bool header_valid(const Header& header) {
        return header.magic == HEADER_MAGIC && header.version == HEADER_CURRENT_VERSION && header.checksum == header_checksum(header);
    }

    // Whether a format() may have stopped before its last sync. Nothing was committed since then, so
    // the WAL files are exactly as it created them, and formatting again loses nothing.
    // @note `header` may be valid: a failed sync can leave it readable but not durable
    static coroutine::Task<bool> creation_interrupted(Storage& storage, const Header& header, U64 page_size) {
        if (os::file_get_stats(storage.db).byte_count > FIRST_BITSET_PAGE * page_size) {
            co_return false;
        }
        if (header_valid(header) && header.wal_count != storage.wals.cap) {
            co_return false;
        }
        for (U64 i = 0; i < storage.wals.cap; i++) {
            Wal& wal = storage.wals[i];
            if (co_await wal::load(wal, *storage.io, page_size) != wal::LoadResult::Loaded) {
                co_return false;
            }
            U64  database_id = header_valid(header) ? header.database_id : storage.wals[0].header.database_id;
            bool as_created  = wal.header.generation == i + 1 && wal.next_seq == 0;
            if (!as_created || wal.header.database_id != database_id) {
                co_return false;
            }
        }
        co_return true;
    }

    static void require_header(const Header& header, U64 wal_count) {
        assert_true_always(header.magic == HEADER_MAGIC, "not a plexdb database file");
        assert_true_always(header.version == HEADER_CURRENT_VERSION, "database was written by a build with another file format");
        assert_true_always(header_valid(header), "database header is damaged");
        assert_true_always(header.wal_count == wal_count, "database was created with another number of WAL files");
    }

    static coroutine::Task<> replay(Storage& storage, Wal& wal) {
        UniquePtr<U8> buf{os::allocate(storage.page_size), storage.page_size};
        for (auto& pair : wal.wal_index) {
            co_await wal::read_frame(wal, *storage.io, pair.first, pair.second, buf.ptr);
            U64 db_start = storage.page_size * pair.first;
            co_await aio::file_write(*storage.io, storage.db, Rng1U64{.start = db_start, .end = db_start + storage.page_size}, buf.ptr);
        }
    }

    // Commits everything in `from` to `to` again.
    static coroutine::Task<> copy_commits(Storage& storage, Wal& from, Wal& to, S64 timestamp) {
        constexpr U64                COPY_PAGES = 64;
        U64                          page_size  = storage.page_size;
        UniquePtr<U8>                data{os::allocate(COPY_PAGES * page_size), COPY_PAGES * page_size};
        DynamicArray<wal::PageWrite> writes;
        U64                          copied = 0;
        for (auto& pair : from.wal_index) {
            U8* page = data.ptr + writes.length * page_size;
            co_await wal::read_frame(from, *storage.io, pair.first, pair.second, page);
            push_back(writes, wal::PageWrite{.page_idx = pair.first, .data = page});
            copied++;
            TArrayView<const wal::PageWrite> batch{writes.ptr, writes.length};
            if (copied == length(from.wal_index)) {
                co_await wal::commit(to, *storage.io, batch, timestamp);
            } else if (writes.length == COPY_PAGES) {
                co_await wal::append_frames(to, *storage.io, batch);
                clear(writes);
            }
        }
    }

    static coroutine::Task<> load_wal(Storage& storage, U64 database_id, Wal& wal) {
        wal::LoadResult res = co_await wal::load(wal, *storage.io, storage.page_size);
        assert_true_always(res != wal::LoadResult::Empty, "a WAL file of this database is missing or empty: it may have held committed transactions");
        assert_true_always(res != wal::LoadResult::Unsupported, "WAL was written by a build with another file format");
        assert_true_always(res != wal::LoadResult::Corrupt, "WAL is corrupt: committed records or its current header were damaged after they were written");
        assert_true_always(wal.header.database_id == database_id, "WAL file belongs to another database");
    }

    // returns the newest timestamp written
    static coroutine::Task<S64> recover(Storage& storage, U64 database_id) {
        aio::FileIOContext& io = *storage.io;
        co_await coroutine::when_all(TArrayView<Wal, U64>(storage.wals), [&](Wal& wal) { return load_wal(storage, database_id, wal); });

        S64 timestamp = 0;
        for (const Wal& wal : storage.wals) {
            timestamp = max(timestamp, wal.timestamp);
        }

        // lowest generation first, so newer frames overwrite older
        CappedArray<U32, MAX_WAL_FILE_COUNT> order;
        for (U32 wal_idx = 0; wal_idx < storage.wals.cap; wal_idx++) {
            push_back(order, wal_idx);
        }
        sort::sort(TArrayView<U32, U64>(order), [&](U32 a, U32 b) {
            return storage.wals[a].header.generation < storage.wals[b].header.generation;
        });

        U32 written = 0; // how many of them, up to the last one holding commits
        for (U32 i = 0; i < order.cap; i++) {
            // @note each reset moves a file past every file's generation, so two never share one
            assert_true_always(
                i == 0 || storage.wals[order[i - 1]].header.generation != storage.wals[order[i]].header.generation,
                "WAL is corrupt: two WAL files have the same generation"
            );
            if (length(storage.wals[order[i]].wal_index) > 0) {
                written = i + 1;
            }
        }
        for (U32 i = 0; i + 1 < written; i++) {
            co_await replay(storage, storage.wals[order[i]]);
        }
        if (written > 1) {
            co_await aio::file_sync(io, storage.db);
        }

        // @note if an earlier process stopped because a sync failed, the last commits may be readable
        // but not durable, and syncing again would not tell. They need a durable copy before the db
        // file holds any of them. A lone WAL has nowhere to copy them
        if (written > 0) {
            Wal& last = storage.wals[order[written - 1]];
            if (order.cap > 1) {
                U32 spare_at = written > 1 ? 0 : 1; // empty, or replayed above
                U32 spare    = order[spare_at];
                co_await wal::reset(storage.wals[spare], io, next_generation(storage), timestamp);
                co_await copy_commits(storage, last, storage.wals[spare], timestamp);
                for (U32 i = spare_at; i + 1 < order.cap; i++) {
                    order[i] = order[i + 1];
                }
                order[order.cap - 1] = spare; // the newest now
            }
            co_await replay(storage, last);
            co_await aio::file_sync(io, storage.db);
        }

        // @note always reset, even with nothing committed, so a new generation never follows stale
        // records; oldest first, so a crash in between cannot leave it to replay over a newer one
        for (U32 wal_idx : order) {
            co_await wal::reset(storage.wals[wal_idx], io, next_generation(storage), timestamp);
        }
        storage.active = order[0];
        co_return timestamp;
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

        bool   created = os::file_get_stats(options.db).byte_count == 0;
        Header header{};
        if (!created) {
            header        = co_await read_header(p.storage);
            U64 page_size = header_valid(header) ? header.page_size : config.page_size;
            created       = co_await creation_interrupted(p.storage, header, page_size);
        }
        if (created) {
            co_await format(p.storage, config.page_size);
        } else {
            require_header(header, p.storage.wals.cap);
            p.storage.page_size = header.page_size;
            // @note an earlier process may have stopped before its sync
            co_await aio::file_sync(io, options.db);
            p.writer.timestamp = co_await recover(p.storage, header.database_id);
        }
        // after recovery, so the db file holds the newest committed extent
        p.writer.extent = co_await read_extent(p.storage);
        os::file_resize_zero(options.db, p.writer.extent * p.storage.page_size);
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
