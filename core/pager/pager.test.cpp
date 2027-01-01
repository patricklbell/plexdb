#include <catch2/catch_test_macros.hpp>
#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_adapters.hpp>
#include <catch2/generators/catch_generators_random.hpp>

#include <plexdb/test_macros/test_macros.h>

#include <coroutine>
#include <vector>
#include <algorithm>
#include <random>
#include <ranges>
#include <memory>
#include <set>
#include <cinttypes>

import plexdb.base;
import plexdb.aio;
import plexdb.coroutine;
import plexdb.os;
import plexdb.pager;
import plexdb.pager.types;
import plexdb.pager.wal;
import xxhash;
import plexdb.test.pager_helpers;
import plexdb.test.random;
import plexdb.test.sim_disk;
import plexdb.test.sim_io;

using namespace plexdb;

// a read handle cannot write; a write handle reads its own pages
template<typename H>
concept WritesPages = requires(H h) {
    pager::rwpage(h, 1);
    pager::new_page(h);
    pager::delete_page(h, 1);
};
template<typename H>
concept ReadsPages = requires(H h) { pager::rpage(h, 1); };
static_assert(!WritesPages<pager::ReadHandle> && ReadsPages<pager::ReadHandle>);
static_assert(WritesPages<pager::WriteHandle> && ReadsPages<pager::WriteHandle>);

PAGER_TEST_CASE("write and check read back", "[plexdb.pager]") {
    os::File f{os::file_tmp()};
    os::File f_wal{os::file_tmp()};
    REQUIRE(!os::is_zero_handle(f));

    U64 page_size = 128;
    U64 pidx;
    U8  data[] = "some data";
    REQUIRE(sizeof(data) <= page_size);

    {
        Pager pager;
        co_await create_test_pager(pager, f, f_wal, page_size);
        pager::WriteTx tx = co_await pager::begin_write(pager);
        pidx              = co_await new_page(tx.handle);
        U8* buffer        = co_await rwpage(tx.handle, pidx);
        os::memory_copy(buffer, data, sizeof(data));
        co_await pager::commit(move(tx));
        co_await close_test_pager(pager);
    }

    {
        Pager pager;
        co_await open_test_pager(pager, f, f_wal);
        REQUIRE(pager.storage.page_size == page_size);
        pager::WriteTx tx = co_await pager::begin_write(pager);
        REQUIRE(ArrayView(data) == co_await rpage(tx.handle, pidx));
        co_await pager::commit(move(tx));
        co_await close_test_pager(pager);
    }
}

PAGER_TEST_CASE("the root page and the extent are pages committed like any other", "[plexdb.pager]") {
    os::File f{os::file_tmp()};
    os::File f_wal{os::file_tmp()};
    U64      page_size = 128;
    U64      last      = 0;
    {
        Pager pager;
        co_await create_test_pager(pager, f, f_wal, page_size);
        REQUIRE(pager.writer.extent == pager::FIRST_BITSET_PAGE);
        pager::WriteTx tx = co_await pager::begin_write(pager);
        REQUIRE((co_await rpage(tx.handle, pager::ROOT_PAGE))[0] == 0);
        os::memory_set(co_await rwpage(tx.handle, pager::ROOT_PAGE), 0x5C, page_size);
        for (int i = 0; i < 3; i++) {
            last = co_await new_page(tx.handle);
        }
        co_await pager::commit(move(tx));
        co_await close_test_pager(pager);
    }
    {
        Pager pager;
        co_await open_test_pager(pager, f, f_wal);
        REQUIRE(pager.writer.extent == last + 1);
        pager::ReadTx reader = co_await pager::begin_read(pager);
        REQUIRE((co_await rpage(reader.handle, pager::ROOT_PAGE))[page_size - 1] == 0x5C);
        pager::end(reader);

        pager::WriteTx tx = co_await pager::begin_write(pager);
        co_await delete_page(tx.handle, last);
        co_await pager::commit(move(tx));
        REQUIRE(pager.writer.extent == last);
        co_await close_test_pager(pager);
        REQUIRE(os::file_get_stats(f).byte_count == last * page_size);
    }
}

PAGER_TEST_CASE("write many pages and check free reclaims space", "[plexdb.pager]") {
    os::File f{os::file_tmp()};
    os::File f_wal{os::file_tmp()};
    REQUIRE(!os::is_zero_handle(f));

    U64   page_size = 64;
    Pager pager;
    co_await create_test_pager(pager, f, f_wal, page_size);
    pager::WriteTx tx            = co_await pager::begin_write(pager);
    U64            initial_pages = pager.writer.extent;
    U64            initial_bytes = os::file_get_stats(f).byte_count;

    std::vector<U64> pages{};
    for (int i = 0; i < 1000; i++) {
        pages.push_back(co_await new_page(tx.handle));
    }

    SECTION("forward free") {
        for (const auto& page : std::views::reverse(pages)) {
            co_await delete_page(tx.handle, page);
        }
    }
    SECTION("reverse free") {
        for (const auto& page : pages) {
            co_await delete_page(tx.handle, page);
        }
    }
    SECTION("random free") {
        std::mt19937 rng(GENERATE(take(1, random(0_u32, MAX_U32))));
        std::shuffle(pages.begin(), pages.end(), rng);

        for (const auto& page : pages) {
            co_await delete_page(tx.handle, page);
        }
    }

    co_await pager::commit(move(tx));
    co_await close_test_pager(pager);
    REQUIRE(pager.writer.extent == initial_pages);
    REQUIRE(os::file_get_stats(f).byte_count == initial_bytes);
}

PAGER_TEST_CASE("write many pages and check random free does not increase size", "[plexdb.pager]") {
    os::File f{os::file_tmp()};
    os::File f_wal{os::file_tmp()};
    REQUIRE(!os::is_zero_handle(f));

    U64 page_size = 64;

    U64              total_pages_after_write;
    U64              total_bytes_after_write;
    std::vector<U64> pages{};
    {
        Pager pager;
        co_await create_test_pager(pager, f, f_wal, page_size);
        pager::WriteTx tx = co_await pager::begin_write(pager);
        for (int i = 0; i < 1000; i++) {
            pages.push_back(co_await new_page(tx.handle));
        }
        co_await pager::commit(move(tx));
        total_pages_after_write = pager.writer.extent;
        co_await close_test_pager(pager);
        total_bytes_after_write = os::file_get_stats(f).byte_count;
    }

    {
        std::mt19937 rng(GENERATE(take(1, random(0_u32, MAX_U32))));
        std::shuffle(pages.begin(), pages.end(), rng);

        Pager pager;

        co_await open_test_pager(pager, f, f_wal);
        pager::WriteTx tx = co_await pager::begin_write(pager);
        for (int i = 0; i < 100; i++) {
            co_await delete_page(tx.handle, pages[i]);
        }
        co_await pager::commit(move(tx));

        REQUIRE(pager.writer.extent <= total_pages_after_write);
        co_await close_test_pager(pager);
        REQUIRE(os::file_get_stats(f).byte_count <= total_bytes_after_write);
    }
}

PAGER_TEST_CASE("pager handles different page sizes and writes", "[plexdb.pager]") {
    os::File f{os::file_tmp()};
    os::File f_wal{os::file_tmp()};
    REQUIRE(!os::is_zero_handle(f));

    U64 page_size = GENERATE(64_u64, 128_u64, 4096_u64, 65536_u64);

    Pager pager;

    co_await create_test_pager(pager, f, f_wal, page_size);
    pager::WriteTx tx = co_await pager::begin_write(pager);

    std::vector<U8> buffer(page_size, 0xAA);
    U64             pidx = co_await new_page(tx.handle);
    os::memory_copy(co_await rwpage(tx.handle, pidx), buffer.data(), buffer.size());
    REQUIRE(ArrayView(buffer.data(), sizeof(U8), buffer.size()) == co_await rpage(tx.handle, pidx));

    os::memory_copy(co_await rwpage(tx.handle, pidx), buffer.data(), 0);
    REQUIRE(ArrayView(buffer.data(), sizeof(U8), buffer.size()) == co_await rpage(tx.handle, pidx));

    co_await pager::commit(move(tx));
    co_await close_test_pager(pager);
}

PAGER_TEST_CASE("pager randomized stress and reuse freed pages", "[plexdb.pager]") {
    os::File f{os::file_tmp()};
    os::File f_wal{os::file_tmp()};
    REQUIRE(!os::is_zero_handle(f));

    U64   page_size = 64;
    Pager pager;
    co_await create_test_pager(pager, f, f_wal, page_size);
    pager::WriteTx tx = co_await pager::begin_write(pager);

    std::vector<U64> pages;
    for (int i = 0; i < 500; ++i) {
        pages.push_back(co_await new_page(tx.handle));
    }

    std::mt19937 rng(123);
    std::shuffle(pages.begin(), pages.end(), rng);
    for (int i = 0; i < 200; ++i) {
        co_await delete_page(tx.handle, pages[i]);
    }

    for (int i = 0; i < 200; ++i) {
        co_await new_page(tx.handle);
    }
    co_await pager::commit(move(tx));
    co_await close_test_pager(pager);
}

PAGER_TEST_CASE("an allocation writes only the free map page of its own block", "[plexdb.pager][freemap]") {
    os::File      f{os::file_tmp()};
    os::File      f_wal{os::file_tmp()};
    constexpr U64 PAGE_SIZE       = 64;
    constexpr U64 PAGES_PER_BLOCK = PAGE_SIZE * 8 + 1;
    constexpr U64 BLOCK_COUNT     = 20;

    Pager pager;
    co_await create_test_pager(pager, f, f_wal, PAGE_SIZE);
    {
        pager::WriteTx tx = co_await pager::begin_write(pager);
        while (pager.writer.extent < pager::FIRST_BITSET_PAGE + BLOCK_COUNT * PAGES_PER_BLOCK) {
            co_await new_page(tx.handle);
        }
        co_await pager::commit(move(tx));
    }
    bool reopen = GENERATE(false, true);
    if (reopen) {
        co_await close_test_pager(pager);
    }
    Pager  reopened;
    Pager& used = reopen ? reopened : pager;
    if (reopen) {
        co_await open_test_pager(reopened, f, f_wal);
    }

    {
        // the new page, its block's free map page and the extent
        pager::WriteTx tx = co_await pager::begin_write(used);
        co_await new_page(tx.handle);
        U64 written = 0;
        for (const auto& pair : used.writer.pages) {
            written += U64(pair.second.dirty);
        }
        CHECK(written == 3);
        co_await pager::commit(move(tx));
    }
    {
        // full blocks are not looked at again
        pager::WriteTx tx = co_await pager::begin_write(used);
        co_await new_page(tx.handle);
        CHECK(length(used.writer.pages) == 3);
        co_await pager::commit(move(tx));
    }
    co_await close_test_pager(used);
}

PAGER_TEST_CASE("random allocations return the lowest free page", "[plexdb.pager][freemap][random]") {
    os::File      f{os::file_tmp()};
    os::File      f_wal{os::file_tmp()};
    constexpr U64 PAGE_SIZE       = 64;
    constexpr U64 PAGES_PER_BLOCK = PAGE_SIZE * 8 + 1;

    U32 seed = GENERATE(take(4, random(0_u32, MAX_U32)));
    CAPTURE(seed);
    std::mt19937 rng(seed);

    auto pager = std::make_unique<Pager>();
    co_await create_test_pager(*pager, f, f_wal, PAGE_SIZE);

    std::set<U64> used;
    bool          committed   = false;
    auto          lowest_free = [](const std::set<U64>& pages) {
        U64 page = pager::FIRST_BITSET_PAGE;
        for (;; page++) {
            bool is_map = (page - pager::FIRST_BITSET_PAGE) % PAGES_PER_BLOCK == 0;
            if (!is_map && !pages.contains(page)) {
                return page;
            }
        }
    };

    for (int step = 0; step < 60; step++) {
        pager::WriteTx tx     = co_await pager::begin_write(*pager);
        std::set<U64>  before = used;
        // alternates growing over several blocks and shrinking
        bool grow = step / 10 % 2 == 0;
        for (U64 i = rng() % 400; i > 0; i--) {
            bool allocate = used.empty() || (rng() % 4 == 0) != grow;
            if (allocate) {
                U64 expected = lowest_free(used);
                U64 page     = co_await new_page(tx.handle);
                REQUIRE(page == expected);
                used.insert(page);
            } else {
                auto it = used.lower_bound(rng() % (*used.rbegin() + 1));
                co_await delete_page(tx.handle, *it);
                used.erase(it);
            }
        }
        if (rng() % 3 == 0) {
            pager::rollback(tx);
            used = move(before);
        } else {
            co_await pager::commit(move(tx));
            committed = true;
        }
        pager::validate(*pager);
        // @note a database without a commit opens as a new one
        if (committed && rng() % 10 == 0) {
            co_await close_test_pager(*pager);
            pager = std::make_unique<Pager>();
            co_await open_test_pager(*pager, f, f_wal);
        }
    }
    co_await close_test_pager(*pager);
}

PAGER_TEST_CASE("pager flush and file size consistency", "[plexdb.pager]") {
    os::File f{os::file_tmp()};
    REQUIRE(!os::is_zero_handle(f));
    os::File walf{os::file_tmp()};
    REQUIRE(!os::is_zero_handle(walf));

    U64   page_size = 128;
    Pager pager;
    co_await create_test_pager(pager, f, walf, page_size);
    pager::WriteTx  tx   = co_await pager::begin_write(pager);
    U64             pidx = co_await new_page(tx.handle);
    std::vector<U8> buffer(page_size, 0x55);
    os::memory_copy(co_await rwpage(tx.handle, pidx), buffer.data(), buffer.size());
    co_await pager::commit(move(tx));
    REQUIRE(os::file_get_stats(f).byte_count >= page_size);
    co_await close_test_pager(pager);
}

PAGER_TEST_CASE("pager large-scale allocation", "[plexdb.pager]") {
    os::File f{os::file_tmp()};
    os::File f_wal{os::file_tmp()};
    REQUIRE(!os::is_zero_handle(f));

    U64   page_size = 64;
    Pager pager;
    co_await create_test_pager(pager, f, f_wal, page_size);
    pager::WriteTx tx = co_await pager::begin_write(pager);

    for (int i = 0; i < 600; ++i) {
        co_await new_page(tx.handle);
    }
    REQUIRE(pager.writer.extent >= 600);

    co_await pager::commit(move(tx));
    co_await close_test_pager(pager);
}

PAGER_TEST_CASE("pager alignment and padding", "[plexdb.pager]") {
    os::File f{os::file_tmp()};
    os::File f_wal{os::file_tmp()};
    REQUIRE(!os::is_zero_handle(f));

    U64   page_size = 72;
    Pager pager;
    co_await create_test_pager(pager, f, f_wal, page_size);
    pager::WriteTx tx = co_await pager::begin_write(pager);

    co_await new_page(tx.handle);
    REQUIRE(os::file_get_stats(f).byte_count % page_size == 0);

    co_await pager::commit(move(tx));
    co_await close_test_pager(pager);
}

PAGER_TEST_CASE("pager partial writes do not corrupt", "[plexdb.pager]") {
    os::File f{os::file_tmp()};
    os::File f_wal{os::file_tmp()};
    REQUIRE(!os::is_zero_handle(f));

    U64 page_size = 64;
    U64 pidx;
    {
        Pager pager;
        co_await create_test_pager(pager, f, f_wal, page_size);
        pager::WriteTx tx = co_await pager::begin_write(pager);
        pidx              = co_await new_page(tx.handle);
        std::vector<U8> buffer(page_size, 0xAA);
        os::memory_copy(co_await rwpage(tx.handle, pidx), buffer.data(), page_size / 2);
        co_await pager::commit(move(tx));
        co_await close_test_pager(pager);
    }

    Pager pager;

    co_await open_test_pager(pager, f, f_wal);
    pager::WriteTx tx       = co_await pager::begin_write(pager);
    auto           readback = co_await rpage(tx.handle, pidx);
    for (U64 i = 0; i < page_size / 2; ++i) {
        REQUIRE(readback[i] == 0xAA);
    }
    co_await pager::commit(move(tx));
    co_await close_test_pager(pager);
}

PAGER_TEST_CASE("pager repeated reopen and free consistency", "[plexdb.pager]") {
    os::File f{os::file_tmp()};
    os::File f_wal{os::file_tmp()};
    REQUIRE(!os::is_zero_handle(f));

    {
        Pager pager;
        co_await create_test_pager(pager, f, f_wal, 64);
        pager::WriteTx tx   = co_await pager::begin_write(pager);
        U64            pidx = co_await new_page(tx.handle);
        co_await delete_page(tx.handle, pidx);
        co_await pager::commit(move(tx));
        co_await close_test_pager(pager);
    }

    {
        Pager pager;
        co_await open_test_pager(pager, f, f_wal);
        pager::WriteTx tx   = co_await pager::begin_write(pager);
        U64            pidx = co_await new_page(tx.handle);
        co_await delete_page(tx.handle, pidx);
        co_await pager::commit(move(tx));
        co_await close_test_pager(pager);
    }
}

// ============================================================================
// WAL tests
// ============================================================================

PAGER_TEST_CASE("write and read back via WAL-enabled pager", "[plexdb.pager.wal]") {
    os::Handle pid      = os::process_get_handle();
    auto       db_path  = fmt("/tmp/plexdb_wal::basic_%" PRIu64 "_db", pid.u64[0]);
    auto       wal_path = fmt("/tmp/plexdb_wal::basic_%" PRIu64 "_wal", pid.u64[0]);

    if (os::file_exists(db_path)) {
        os::file_delete(db_path);
    }
    if (os::file_exists(wal_path)) {
        os::file_delete(wal_path);
    }

    U64 page_size = 128;
    U64 pidx;
    U8  data[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

    {
        os::Handle db  = os::file_open(db_path);
        os::Handle wal = os::file_open(wal_path);
        {
            Pager p;
            co_await create_test_pager(p, db, wal, page_size);
            pager::WriteTx tx = co_await pager::begin_write(p);
            pidx              = co_await new_page(tx.handle);
            os::memory_copy(co_await rwpage(tx.handle, pidx), data, sizeof(data));
            co_await pager::commit(move(tx));
            co_await close_test_pager(p);
        }
        os::file_close(db);
        os::file_close(wal);
    }

    {
        os::Handle db  = os::file_open(db_path);
        os::Handle wal = os::file_open(wal_path);
        {
            Pager p;
            co_await open_test_pager(p, db, wal);
            pager::WriteTx tx = co_await pager::begin_write(p);
            const U8*      rb = co_await rpage(tx.handle, pidx);
            for (U64 i = 0; i < sizeof(data); i++) {
                REQUIRE(rb[i] == data[i]);
            }
            co_await pager::commit(move(tx));
            co_await close_test_pager(p);
        }
        os::file_close(db);
        os::file_close(wal);
    }

    os::file_delete(db_path);
    os::file_delete(wal_path);
}

PAGER_TEST_CASE("committed WAL replays after abrupt process exit", "[plexdb.pager.wal]") {
    os::Handle pid      = os::process_get_handle();
    auto       db_path  = fmt("/tmp/plexdb_wal::crash_%" PRIu64 "_db", pid.u64[0]);
    auto       wal_path = fmt("/tmp/plexdb_wal::crash_%" PRIu64 "_wal", pid.u64[0]);

    if (os::file_exists(db_path)) {
        os::file_delete(db_path);
    }
    if (os::file_exists(wal_path)) {
        os::file_delete(wal_path);
    }

    U64 page_size = 128;
    U64 pidx;
    U8  original[8] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x11, 0x22};
    U8  modified[8] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};

    {
        os::File db{os::file_open(db_path)};
        os::File db_wal{os::file_tmp()};
        {
            Pager p;
            co_await create_test_pager(p, db, db_wal, page_size);
            pager::WriteTx tx = co_await pager::begin_write(p);
            pidx              = co_await new_page(tx.handle);
            os::memory_copy(co_await rwpage(tx.handle, pidx), original, sizeof(original));
            co_await pager::commit(move(tx));
            co_await close_test_pager(p);
        }
    }

    auto child_opt = os::process_fork();
    REQUIRE(static_cast<bool>(child_opt));
    os::Handle child = *child_opt;
    if (os::is_zero_handle(child)) {
        os::Handle child_db  = os::file_open(db_path);
        os::Handle child_wal = os::file_open(wal_path);

        Wal wal = co_await create_test_wal(child_wal, page_size, database_id_of(child_db));

        UniquePtr<U8> buf{os::allocate_zero(page_size), page_size};
        os::file_read(child_db, Rng1U64{.start = page_size * pidx, .end = page_size * (pidx + 1)}, buf.ptr);
        os::memory_copy(buf.ptr, modified, sizeof(modified));
        wal::PageWrite frame_write[1] = {
            {.page_idx = pidx, .data = buf.ptr}
        };
        co_await wal::commit(wal, g_test_sync_file_io_ctx, TArrayView<const wal::PageWrite>{frame_write, 1}, 0);

        os::process_exit(0);
    }
    os::process_wait(child);

    {
        os::Handle db  = os::file_open(db_path);
        os::Handle wal = os::file_open(wal_path);
        {
            Pager p;
            co_await open_test_pager(p, db, wal);
            pager::WriteTx tx = co_await pager::begin_write(p);
            const U8*      rb = co_await rpage(tx.handle, pidx);
            for (U64 i = 0; i < sizeof(modified); i++) {
                REQUIRE(rb[i] == modified[i]);
            }
            co_await pager::commit(move(tx));
            co_await close_test_pager(p);
        }
        os::file_close(db);
        os::file_close(wal);
    }

    os::file_delete(db_path);
    os::file_delete(wal_path);
}

PAGER_TEST_CASE("uncommitted frames do not modify the database", "[plexdb.pager.wal]") {
    os::Handle pid      = os::process_get_handle();
    auto       db_path  = fmt("/tmp/plexdb_wal::nocommit_%" PRIu64 "_db", pid.u64[0]);
    auto       wal_path = fmt("/tmp/plexdb_wal::nocommit_%" PRIu64 "_wal", pid.u64[0]);

    if (os::file_exists(db_path)) {
        os::file_delete(db_path);
    }
    if (os::file_exists(wal_path)) {
        os::file_delete(wal_path);
    }

    U64 page_size = 128;
    U64 pidx;
    U8  original[8] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x11, 0x22};
    U8  modified[8] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};

    {
        os::File db{os::file_open(db_path)}, wal{os::file_open(wal_path)};
        {
            Pager p;
            co_await create_test_pager(p, db, wal, page_size);
            pager::WriteTx tx = co_await pager::begin_write(p);
            pidx              = co_await new_page(tx.handle);
            os::memory_copy(co_await rwpage(tx.handle, pidx), original, sizeof(original));
            co_await pager::commit(move(tx));
            co_await close_test_pager(p);
        }
    }

    auto child_opt = os::process_fork();
    REQUIRE(static_cast<bool>(child_opt));
    os::Handle child = *child_opt;
    if (os::is_zero_handle(child)) {
        os::Handle child_db  = os::file_open(db_path);
        os::Handle child_wal = os::file_open(wal_path);

        Wal wal = co_await create_test_wal(child_wal, page_size, database_id_of(child_db));

        UniquePtr<U8> buf{os::allocate_zero(page_size), page_size};
        os::file_read(child_db, Rng1U64{.start = page_size * pidx, .end = page_size * (pidx + 1)}, buf.ptr);
        os::memory_copy(buf.ptr, modified, sizeof(modified));
        wal::PageWrite frame_write[1] = {
            {.page_idx = pidx, .data = buf.ptr}
        };
        co_await wal::append_frames(wal, g_test_sync_file_io_ctx, TArrayView<const wal::PageWrite>{frame_write, 1});
        // @note appended without a commit frame, so recovery must ignore it

        os::process_exit(0);
    }
    os::process_wait(child);

    {
        os::Handle db  = os::file_open(db_path);
        os::Handle wal = os::file_open(wal_path);
        {
            Pager p;
            co_await open_test_pager(p, db, wal);
            pager::WriteTx tx = co_await pager::begin_write(p);
            const U8*      rb = co_await rpage(tx.handle, pidx);
            for (U64 i = 0; i < sizeof(original); i++) {
                REQUIRE(rb[i] == original[i]);
            }
            co_await pager::commit(move(tx));
            co_await close_test_pager(p);
        }
        os::file_close(db);
        os::file_close(wal);
    }

    os::file_delete(db_path);
    os::file_delete(wal_path);
}

PAGER_TEST_CASE("SIGKILL after commit triggers WAL recovery", "[plexdb.pager.wal]") {
    os::Handle pid      = os::process_get_handle();
    auto       db_path  = fmt("/tmp/plexdb_wal::sigkill_%" PRIu64 "_db", pid.u64[0]);
    auto       wal_path = fmt("/tmp/plexdb_wal::sigkill_%" PRIu64 "_wal", pid.u64[0]);

    if (os::file_exists(db_path)) {
        os::file_delete(db_path);
    }
    if (os::file_exists(wal_path)) {
        os::file_delete(wal_path);
    }

    U64 page_size = 128;
    U64 pidx;
    U8  original[8] = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80};
    U8  modified[8] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};

    {
        os::File db{os::file_open(db_path)}, wal{os::file_open(wal_path)};
        {
            Pager p;
            co_await create_test_pager(p, db, wal, page_size);
            pager::WriteTx tx = co_await pager::begin_write(p);
            pidx              = co_await new_page(tx.handle);
            os::memory_copy(co_await rwpage(tx.handle, pidx), original, sizeof(original));
            co_await pager::commit(move(tx));
            co_await close_test_pager(p);
        }
    }

    os::Notifier notifier{};

    auto child_opt = os::process_fork();
    REQUIRE(static_cast<bool>(child_opt));
    os::Handle child = *child_opt;
    if (os::is_zero_handle(child)) {
        os::Handle child_db  = os::file_open(db_path);
        os::Handle child_wal = os::file_open(wal_path);

        Wal wal = co_await create_test_wal(child_wal, page_size, database_id_of(child_db));

        UniquePtr<U8> buf{os::allocate_zero(page_size), page_size};
        os::file_read(child_db, Rng1U64{.start = page_size * pidx, .end = page_size * (pidx + 1)}, buf.ptr);
        os::memory_copy(buf.ptr, modified, sizeof(modified));
        wal::PageWrite frame_write[1] = {
            {.page_idx = pidx, .data = buf.ptr}
        };
        co_await wal::commit(wal, g_test_sync_file_io_ctx, TArrayView<const wal::PageWrite>{frame_write, 1}, 0);

        os::signal_notify_safe(notifier);
        os::process_pause();
    }

    U8 byte = 0;
    os::stream_read(notifier.read, &byte, 1);
    os::signal_send_kill(child);
    os::process_wait(child);

    {
        os::Handle db  = os::file_open(db_path);
        os::Handle wal = os::file_open(wal_path);
        {
            Pager p;
            co_await open_test_pager(p, db, wal);
            pager::WriteTx tx = co_await pager::begin_write(p);
            const U8*      rb = co_await rpage(tx.handle, pidx);
            for (U64 i = 0; i < sizeof(modified); i++) {
                REQUIRE(rb[i] == modified[i]);
            }
            co_await pager::commit(move(tx));
            co_await close_test_pager(p);
        }
        os::file_close(db);
        os::file_close(wal);
    }

    os::file_delete(db_path);
    os::file_delete(wal_path);
}

// ============================================================================
// WAL single-sync commit and recovery
// ============================================================================
namespace {
    constexpr U64 WAL_TEST_PAGE_SIZE = 128;

    struct WalTestPages {
        U64 a;
        U64 b;
    };

    // two pages filled with 0x0A / 0x0B, checkpointed into the db file, WAL left empty
    coroutine::Task<WalTestPages> wal_test_setup(os::Handle db, os::Handle wal_f) {
        WalTestPages pages{};
        Pager        p;
        co_await create_test_pager(p, db, wal_f, WAL_TEST_PAGE_SIZE);
        {
            pager::WriteTx tx = co_await pager::begin_write(p);
            pages.a           = co_await new_page(tx.handle);
            pages.b           = co_await new_page(tx.handle);
            os::memory_set(co_await rwpage(tx.handle, pages.a), 0x0A, WAL_TEST_PAGE_SIZE);
            os::memory_set(co_await rwpage(tx.handle, pages.b), 0x0B, WAL_TEST_PAGE_SIZE);
            co_await pager::commit(move(tx));
        }
        co_await settle();
        REQUIRE(p.storage.wals[p.storage.active].frame_count == 0);
        co_await close_test_pager(p);
        co_return pages;
    }

    // reopens (running recovery) and checks every byte of both pages
    coroutine::Task<> wal_test_require(os::Handle db, os::Handle wal_f, WalTestPages pages, U8 expected_a, U8 expected_b) {
        Pager p;
        co_await open_test_pager(p, db, wal_f);
        pager::WriteTx tx = co_await pager::begin_write(p);
        const U8*      ra = co_await rpage(tx.handle, pages.a);
        const U8*      rb = co_await rpage(tx.handle, pages.b);
        for (U64 i = 0; i < WAL_TEST_PAGE_SIZE; i++) {
            REQUIRE(ra[i] == expected_a);
            REQUIRE(rb[i] == expected_b);
        }
        co_await pager::commit(move(tx));
        co_await close_test_pager(p);
    }

    // first block of the record_idx-th record, for records of one frame each
    U64 wal_test_record_block(U64 record_idx) {
        return wal::FIRST_RECORD_BLOCK + record_idx * wal::record_blocks(WAL_TEST_PAGE_SIZE, 1);
    }

    void wal_test_flip_byte(os::Handle wal_f, U64 offset) {
        U8 byte = 0;
        os::file_read(wal_f, Rng1U64{.start = offset, .end = offset + 1}, &byte);
        byte ^= 0xFF;
        os::file_write(wal_f, Rng1U64{.start = offset, .end = offset + 1}, &byte);
    }

    // damages the data block of the record_idx-th one-frame record
    void wal_test_corrupt_frame(os::Handle wal_f, U64 record_idx) {
        wal_test_flip_byte(wal_f, (wal_test_record_block(record_idx) + 1) * WAL_TEST_PAGE_SIZE);
    }

    coroutine::Task<> wal_test_commit(Wal& w, U64 page_idx, U8 fill) {
        U8 page[WAL_TEST_PAGE_SIZE];
        os::memory_set(page, fill, WAL_TEST_PAGE_SIZE);
        wal::PageWrite tx[1] = {
            {.page_idx = page_idx, .data = page}
        };
        co_await wal::commit(w, g_test_sync_file_io_ctx, TArrayView<const wal::PageWrite>{tx, 1}, 0);
    }

    coroutine::Task<wal::LoadResult> wal_test_load(os::Handle wal_f, Wal& w) {
        w = Wal{.file = wal_f, .sizing = TEST_WAL_SIZING};
        co_return co_await wal::load(w, g_test_sync_file_io_ctx, WAL_TEST_PAGE_SIZE);
    }
}

PAGER_TEST_CASE("WAL commit issues one sync per write transaction and none for read-only", "[plexdb.pager.wal]") {
    SimStorage storage;
    os::Handle db    = sim_file(storage.disk, "db");
    os::Handle wal_f = sim_file(storage.disk, "wal");

    Pager p;

    pager::Config config{.page_size = WAL_TEST_PAGE_SIZE, .checkpoint_interval = MAX_U64};
    co_await create_test_pager(p, {.db = db, .wal = {wal_f}, .config = config}, storage.ctx);

    U64  syncs_before = count_issued(storage.io, sim_ops(SimOpKind::Sync));
    auto sync_count   = [&]() {
        return count_issued(storage.io, sim_ops(SimOpKind::Sync)) - syncs_before;
    };

    U64 pidx;
    {
        pager::WriteTx tx = co_await pager::begin_write(p);
        pidx              = co_await new_page(tx.handle);
        os::memory_set(co_await rwpage(tx.handle, pidx), 0x5A, WAL_TEST_PAGE_SIZE);
        co_await pager::commit(move(tx));
    }
    REQUIRE(sync_count() == 1);

    {
        pager::WriteTx tx = co_await pager::begin_write(p);
        const U8*      r  = co_await rpage(tx.handle, pidx);
        REQUIRE(r[0] == 0x5A);
        co_await pager::commit(move(tx));
    }
    REQUIRE(sync_count() == 1);
    REQUIRE(p.checkpoint.commits_since == 1);

    co_await close_test_pager(p);
}

PAGER_TEST_CASE("WAL recovery replays committed transactions up to a torn frame", "[plexdb.pager.wal]") {
    os::File db{os::file_tmp()};
    os::File wal_f{os::file_tmp()};
    auto     pages = co_await wal_test_setup(db, wal_f);

    {
        Wal w = co_await create_test_wal(wal_f, WAL_TEST_PAGE_SIZE, database_id_of(db));
        U8  page_a[WAL_TEST_PAGE_SIZE];
        U8  page_b[WAL_TEST_PAGE_SIZE];
        os::memory_set(page_a, 0xA1, WAL_TEST_PAGE_SIZE);
        os::memory_set(page_b, 0xB1, WAL_TEST_PAGE_SIZE);
        wal::PageWrite tx1[1] = {
            {.page_idx = pages.a, .data = page_a}
        };
        wal::PageWrite tx2[1] = {
            {.page_idx = pages.b, .data = page_b}
        };
        co_await wal::commit(w, g_test_sync_file_io_ctx, TArrayView<const wal::PageWrite>{tx1, 1}, 0);
        co_await wal::commit(w, g_test_sync_file_io_ctx, TArrayView<const wal::PageWrite>{tx2, 1}, 0);
    }

    SECTION("intact WAL replays both transactions") {
        co_await wal_test_require(db, wal_f, pages, 0xA1, 0xB1);
    }
    SECTION("torn second transaction is dropped, first is kept") {
        wal_test_corrupt_frame(wal_f, 1);
        co_await wal_test_require(db, wal_f, pages, 0xA1, 0x0B);
    }
    SECTION("a damaged first transaction followed by a later durable one is corruption, not a tail") {
        wal_test_corrupt_frame(wal_f, 0);
        Wal w;
        REQUIRE(co_await wal_test_load(wal_f, w) == wal::LoadResult::Corrupt);
    }
}

PAGER_TEST_CASE("WAL frames appended before a commit become durable with it", "[plexdb.pager.wal]") {
    os::File db{os::file_tmp()};
    os::File wal_f{os::file_tmp()};
    auto     pages = co_await wal_test_setup(db, wal_f);

    {
        Wal w = co_await create_test_wal(wal_f, WAL_TEST_PAGE_SIZE, database_id_of(db));
        U8  page_a[WAL_TEST_PAGE_SIZE];
        U8  page_b[WAL_TEST_PAGE_SIZE];
        os::memory_set(page_a, 0xA2, WAL_TEST_PAGE_SIZE);
        os::memory_set(page_b, 0xB2, WAL_TEST_PAGE_SIZE);
        wal::PageWrite first[1] = {
            {.page_idx = pages.a, .data = page_a}
        };
        wal::PageWrite last[1] = {
            {.page_idx = pages.b, .data = page_b}
        };
        co_await wal::append_frames(w, g_test_sync_file_io_ctx, TArrayView<const wal::PageWrite>{first, 1});
        co_await wal::commit(w, g_test_sync_file_io_ctx, TArrayView<const wal::PageWrite>{last, 1}, 0);
    }

    co_await wal_test_require(db, wal_f, pages, 0xA2, 0xB2);
}

PAGER_TEST_CASE("WAL reset discards committed frames", "[plexdb.pager.wal]") {
    os::File db{os::file_tmp()};
    os::File wal_f{os::file_tmp()};
    auto     pages = co_await wal_test_setup(db, wal_f);

    {
        Wal w = co_await create_test_wal(wal_f, WAL_TEST_PAGE_SIZE, database_id_of(db));
        U8  page_a[WAL_TEST_PAGE_SIZE];
        os::memory_set(page_a, 0xA3, WAL_TEST_PAGE_SIZE);
        wal::PageWrite tx1[1] = {
            {.page_idx = pages.a, .data = page_a}
        };
        co_await wal::commit(w, g_test_sync_file_io_ctx, TArrayView<const wal::PageWrite>{tx1, 1}, 0);
        co_await wal::reset(w, g_test_sync_file_io_ctx, w.header.generation + 1, 0);
    }

    co_await wal_test_require(db, wal_f, pages, 0x0A, 0x0B);
}

PAGER_TEST_CASE("WAL records of an older generation after the end are not replayed", "[plexdb.pager.wal]") {
    os::File db{os::file_tmp()};
    os::File wal_f{os::file_tmp()};
    auto     pages = co_await wal_test_setup(db, wal_f);

    // generation 1: two committed records, replayed and checkpointed on the next open
    {
        Wal w = co_await create_test_wal(wal_f, WAL_TEST_PAGE_SIZE, database_id_of(db));
        co_await wal_test_commit(w, pages.a, 0xA4);
        co_await wal_test_commit(w, pages.b, 0xB4);
    }
    // generation 2 overwrites record 0 only; generation 1's record 1 stays right after it
    {
        Pager p;
        co_await open_test_pager(p, db, wal_f);
        p.config.checkpoint_interval = MAX_U64;
        pager::WriteTx tx            = co_await pager::begin_write(p);
        os::memory_set(co_await rwpage(tx.handle, pages.a), 0xA5, WAL_TEST_PAGE_SIZE);
        co_await pager::commit(move(tx));
        REQUIRE(p.storage.wals[p.storage.active].frame_count == 1);
        co_await close_test_pager(p);
    }
    co_await wal_test_require(db, wal_f, pages, 0xA5, 0xB4);
}

PAGER_TEST_CASE("WAL damage before a later sync group is reported as corruption", "[plexdb.pager.wal]") {
    os::File wal_f{os::file_tmp()};
    {
        Wal w = co_await create_test_wal(wal_f, WAL_TEST_PAGE_SIZE);
        co_await wal_test_commit(w, 1, 0xA1);
        co_await wal_test_commit(w, 2, 0xB1);
    }
    Wal w;
    REQUIRE(co_await wal_test_load(wal_f, w) == wal::LoadResult::Loaded);
    REQUIRE(length(w.wal_index) == 2);

    SECTION("damaged data block") {
        wal_test_corrupt_frame(wal_f, 0);
    }
    SECTION("damaged record header") {
        wal_test_flip_byte(wal_f, wal_test_record_block(0) * WAL_TEST_PAGE_SIZE + sizeof(U64) * 2);
    }
    REQUIRE(co_await wal_test_load(wal_f, w) == wal::LoadResult::Corrupt);
}

PAGER_TEST_CASE("WAL torn record within the last sync group is a tail, not corruption", "[plexdb.pager.wal]") {
    os::File wal_f{os::file_tmp()};
    {
        Wal w = co_await create_test_wal(wal_f, WAL_TEST_PAGE_SIZE);
        co_await wal_test_commit(w, 1, 0xA1);
        U8 page[WAL_TEST_PAGE_SIZE];
        os::memory_set(page, 0xB1, WAL_TEST_PAGE_SIZE);
        wal::PageWrite first[1] = {
            {.page_idx = 2, .data = page}
        };
        // records 1 and 2 share one sync, so a crash can leave 1 torn and 2 whole
        co_await wal::append_frames(w, g_test_sync_file_io_ctx, TArrayView<const wal::PageWrite>{first, 1});
        co_await wal_test_commit(w, 3, 0xC1);
    }
    wal_test_corrupt_frame(wal_f, 1);

    Wal w;
    REQUIRE(co_await wal_test_load(wal_f, w) == wal::LoadResult::Loaded);
    REQUIRE(length(w.wal_index) == 1);
    REQUIRE(find(w.wal_index, U64(1)) != nullptr);
}

static coroutine::Task<> require_logged_changes(U64 seed) {
    CAPTURE(seed);
    constexpr U64 PAGE_BYTES = 1024;
    constexpr U64 PAGES      = 6;
    SimRng        rng        = rng_of(seed);
    os::File      wal_f{os::file_tmp()};
    Wal           w = co_await create_test_wal(wal_f, PAGE_BYTES);

    using Page = std::array<U8, PAGE_BYTES>;
    std::vector<Page> committed(PAGES, Page{});
    std::vector<bool> logged(PAGES, false);
    auto              require_pages = [&](Wal& wal) -> coroutine::Task<> {
        for (U64 i = 0; i < PAGES; i++) {
            if (!logged[i]) {
                continue;
            }
            wal::LoggedPage* page = find(wal.wal_index, i);
            REQUIRE(page != nullptr);
            REQUIRE(page->changes.length <= wal::MAX_CHANGES);
            Page read;
            co_await wal::read_page(wal, g_test_sync_file_io_ctx, i, *page, read.data());
            REQUIRE(read == committed[i]);
        }
    };

    U64 small_records = 0;
    for (U64 round = 0; round < 300; round++) {
        std::vector<Page>           pages = committed;
        std::vector<wal::PageWrite> writes;
        for (U64 i = 0; i < PAGES; i++) {
            if (!one_in(rng, 3)) {
                continue;
            }
            // none, a few, or many changed ranges; some of them change nothing
            for (U64 left = below(rng, 4); left > 0; left--) {
                U64 offset = below(rng, PAGE_BYTES);
                U64 length = min(one_in(rng, 6) ? below(rng, PAGE_BYTES) : below(rng, 40), PAGE_BYTES - offset);
                os::memory_set(pages[i].data() + offset, U8(below(rng, 3)), length);
            }
            writes.push_back({.page_idx = i, .data = pages[i].data(), .committed = one_in(rng, 20) ? nullptr : committed[i].data()});
            logged[i] = true;
        }
        if (writes.empty()) {
            continue;
        }
        U64 before = w.end_block;
        co_await wal::commit(w, g_test_sync_file_io_ctx, TArrayView<const wal::PageWrite>{writes.data(), writes.size()}, 0);
        small_records += U64(w.end_block - before < wal::record_blocks(PAGE_BYTES, writes.size()));
        committed = pages;
        if (one_in(rng, 20)) {
            co_await require_pages(w);
        }
    }
    CHECK(small_records > 100);
    co_await require_pages(w);

    Wal loaded{.file = wal_f, .sizing = TEST_WAL_SIZING};
    REQUIRE(co_await wal::load(loaded, g_test_sync_file_io_ctx, PAGE_BYTES) == wal::LoadResult::Loaded);
    REQUIRE(loaded.end_block == w.end_block);
    co_await require_pages(loaded);
}

PAGER_TEST_CASE("WAL logs what changed in a page after logging it whole", "[plexdb.pager.wal]") {
    Seeds seeds = seeds_to_run(8);
    for (U64 seed = seeds.first; seed < seeds.first + seeds.count; seed++) {
        co_await require_logged_changes(seed);
    }
}

PAGER_TEST_CASE("WAL changes that were damaged are a tail, or corruption before a later commit", "[plexdb.pager.wal]") {
    os::File wal_f{os::file_tmp()};
    U8       pages[3][WAL_TEST_PAGE_SIZE]{};
    Wal      w = co_await create_test_wal(wal_f, WAL_TEST_PAGE_SIZE);
    for (U64 i = 0; i < 3; i++) {
        os::memory_copy(pages[i], pages[i - U64(i > 0)], WAL_TEST_PAGE_SIZE);
        pages[i][8 * i]         = U8(i + 1);
        wal::PageWrite write[1] = {
            {.page_idx = 1, .data = pages[i], .committed = i > 0 ? pages[i - 1] : nullptr}
        };
        co_await wal::commit(w, g_test_sync_file_io_ctx, TArrayView<const wal::PageWrite>{write, 1}, 0);
    }
    wal::LoggedPage* page = find(w.wal_index, U64(1));
    REQUIRE(page->changes.length == 2);

    SECTION("the last") {
        wal_test_flip_byte(wal_f, page->changes[1].offset + page->changes[1].byte_count - 1);
        Wal loaded;
        REQUIRE(co_await wal_test_load(wal_f, loaded) == wal::LoadResult::Loaded);
        U8 read[WAL_TEST_PAGE_SIZE];
        co_await wal::read_page(loaded, g_test_sync_file_io_ctx, 1, *find(loaded.wal_index, U64(1)), read);
        REQUIRE(os::memory_compare(read, pages[1], WAL_TEST_PAGE_SIZE) == 0);
    }
    SECTION("one before") {
        wal_test_flip_byte(wal_f, page->changes[0].offset + page->changes[0].byte_count - 1);
        Wal loaded;
        REQUIRE(co_await wal_test_load(wal_f, loaded) == wal::LoadResult::Corrupt);
    }
}

PAGER_TEST_CASE("a page is logged whole again after a checkpoint", "[plexdb.pager.wal]") {
    os::File db{os::file_tmp()};
    os::File wal_f{os::file_tmp()};
    Pager    p;
    co_await create_test_pager(p, {
                                      .db = db, .wal = {wal_f},
                                           .config = {.page_size = 1024, .checkpoint_interval = MAX_U64}
    },
                               g_test_sync_file_io_ctx);
    U64 page = 0;
    {
        pager::WriteTx tx = co_await pager::begin_write(p);
        page              = co_await new_page(tx.handle);
        co_await pager::commit(move(tx));
    }
    auto frames_of_small_write = [&](U8 value) -> coroutine::Task<U64> {
        U64            before                   = p.storage.wals[0].frame_count;
        pager::WriteTx tx                       = co_await pager::begin_write(p);
        (co_await rwpage(tx.handle, page))[100] = value;
        co_await pager::commit(move(tx));
        co_return p.storage.wals[0].frame_count - before;
    };
    CHECK(co_await frames_of_small_write(1) == 0);
    co_await pager::checkpoint(p);
    CHECK(co_await frames_of_small_write(2) == 1);
    CHECK(co_await frames_of_small_write(3) == 0);
    co_await close_test_pager(p);
}

PAGER_TEST_CASE("WAL header copies survive a torn reset and report a damaged current copy", "[plexdb.pager.wal]") {
    os::File wal_f{os::file_tmp()};
    {
        Wal w = co_await create_test_wal(wal_f, WAL_TEST_PAGE_SIZE);
        co_await wal_test_commit(w, 1, 0xA1);
        co_await wal::reset(w, g_test_sync_file_io_ctx, w.header.generation + 1, 0);
        REQUIRE(w.header_slot == 1);
    }

    SECTION("a torn header write falls back to the previous generation") {
        wal_test_flip_byte(wal_f, 1 * WAL_TEST_PAGE_SIZE + sizeof(U64));
        Wal w;
        REQUIRE(co_await wal_test_load(wal_f, w) == wal::LoadResult::Loaded);
        REQUIRE(w.header.generation == 1);
        REQUIRE(find(w.wal_index, U64(1)) != nullptr);
    }
    SECTION("a damaged header whose generation has records is corruption") {
        {
            Wal w;
            REQUIRE(co_await wal_test_load(wal_f, w) == wal::LoadResult::Loaded);
            REQUIRE(w.header.generation == 2);
            co_await wal_test_commit(w, 2, 0xB2);
        }
        wal_test_flip_byte(wal_f, 1 * WAL_TEST_PAGE_SIZE + sizeof(U64));
        Wal w;
        REQUIRE(co_await wal_test_load(wal_f, w) == wal::LoadResult::Corrupt);
    }
}

PAGER_TEST_CASE("WAL of an earlier format is refused, not discarded", "[plexdb.pager.wal]") {
    os::File wal_f{os::file_tmp()};
    U8       old[WAL_TEST_PAGE_SIZE * 4]{};
    os::memory_copy(old, &wal::MAGIC, sizeof(wal::MAGIC));
    old[sizeof(wal::MAGIC) + 1] = 2;
    os::file_write(wal_f, Rng1U64{.start = 0, .end = sizeof(old)}, old);

    Wal w;
    REQUIRE(co_await wal_test_load(wal_f, w) == wal::LoadResult::Unsupported);
}

PAGER_TEST_CASE("WAL grows geometrically and commits never change its size otherwise", "[plexdb.pager.wal]") {
    os::File wal_f{os::file_tmp()};
    Wal      w           = co_await create_test_wal(wal_f, WAL_TEST_PAGE_SIZE);
    U64      initial     = os::file_get_stats(wal_f).byte_count;
    U64      size        = initial;
    U64      size_change = 0;
    REQUIRE(initial == TEST_WAL_SIZING.initial_bytes);
    for (U64 i = 0; i < 200; i++) {
        co_await wal_test_commit(w, i, U8(i));
        U64 now = os::file_get_stats(wal_f).byte_count;
        if (now != size) {
            REQUIRE(now == size * 2);
            size_change++;
            size = now;
        }
    }
    // 200 records of 2 blocks need 402 blocks: 128 → 256 → 512
    REQUIRE(size_change == 2);

    Wal loaded;
    REQUIRE(co_await wal_test_load(wal_f, loaded) == wal::LoadResult::Loaded);
    REQUIRE(length(loaded.wal_index) == 200);
}

PAGER_TEST_CASE("WAL shrinks at a reset once a generation used little of what a burst grew", "[plexdb.pager.wal]") {
    os::File wal_f{os::file_tmp()};
    Wal      w{wal_f, wal::Sizing{.initial_bytes = 8 * WAL_TEST_PAGE_SIZE}};
    co_await wal::create(w, g_test_sync_file_io_ctx, WAL_TEST_PAGE_SIZE, 0);
    auto file_blocks = [&]() {
        return os::file_get_stats(wal_f).byte_count / WAL_TEST_PAGE_SIZE;
    };
    REQUIRE(file_blocks() == 8);

    // a burst: 40 records of 2 blocks double the file to 128 blocks
    for (U64 i = 0; i < 40; i++) {
        co_await wal_test_commit(w, 1 + i % 3, U8(i));
    }
    REQUIRE(file_blocks() == 128);

    // the burst's own generation used most of it: kept
    co_await wal::reset(w, g_test_sync_file_io_ctx, w.header.generation + 1, 0);
    REQUIRE(file_blocks() == 128);

    // a quiet generation uses 2 + 2 * 5 = 12 blocks: back to the smallest doubling holding 24
    for (U64 i = 0; i < 5; i++) {
        co_await wal_test_commit(w, 1, U8(i));
    }
    co_await wal::reset(w, g_test_sync_file_io_ctx, w.header.generation + 1, 0);
    REQUIRE(file_blocks() == 32);
    REQUIRE(w.capacity_blocks == 32);

    co_await wal_test_commit(w, 2, 0x5A);
    Wal loaded;
    REQUIRE(co_await wal_test_load(wal_f, loaded) == wal::LoadResult::Loaded);
    REQUIRE(length(loaded.wal_index) == 1);
}

// ============================================================================
// Versioned page cache
// ============================================================================
namespace {
    constexpr U64 CACHE_TEST_PAGE_SIZE = 128;

    coroutine::Task<> cache_test_pager(Pager& p, os::Handle db, os::Handle wal_f, pager::Config config, aio::FileIOContext& io = g_test_sync_file_io_ctx) {
        config.page_size = CACHE_TEST_PAGE_SIZE;
        co_await create_test_pager(p, {.db = db, .wal = {wal_f}, .config = config}, io);
    }

    coroutine::Task<U64> cache_test_write(Pager& p, U64 pidx, U8 fill) {
        pager::WriteTx tx = co_await pager::begin_write(p);
        if (pidx == 0) {
            pidx = co_await new_page(tx.handle);
        }
        os::memory_set(co_await rwpage(tx.handle, pidx), fill, CACHE_TEST_PAGE_SIZE);
        co_await pager::commit(move(tx));
        co_return pidx;
    }

    enum class Via : U8 {
        ReadTx,
        WriteTx,
    };

    // reads through a transaction of kind `via`, which then ends without writing
    coroutine::Task<U8> read_first_byte(Pager& p, U64 pidx, Via via) {
        pager::ReadTx  rtx;
        pager::WriteTx wtx;
        if (via == Via::ReadTx) {
            rtx = co_await pager::begin_read(p);
        } else {
            wtx = co_await pager::begin_write(p);
        }
        pager::ReadHandle tx    = via == Via::ReadTx ? rtx.handle : pager::ReadHandle(wtx.handle);
        const U8*         r     = co_await rpage(tx, pidx);
        U8                first = r[0];
        for (U64 i = 0; i < CACHE_TEST_PAGE_SIZE; i++) {
            REQUIRE(r[i] == first);
        }
        if (via == Via::WriteTx) {
            co_await pager::commit(move(wtx));
        }
        co_return first;
    }

    coroutine::Task<U8> cache_test_read(Pager& p, U64 pidx, Via via) {
        co_return co_await read_first_byte(p, pidx, via);
    }
}

PAGER_TEST_CASE("page cache survives commit and serves later transactions", "[plexdb.pager.cache]") {
    os::File db{os::file_tmp()};
    os::File wal_f{os::file_tmp()};
    Pager    p;
    co_await cache_test_pager(p, db, wal_f, pager::Config{.checkpoint_interval = MAX_U64});

    U64 pidx = co_await cache_test_write(p, 0, 0x11);
    REQUIRE(find(p.versions.pages, pidx) != nullptr);
    REQUIRE(length(p.writer.pages) == 0);

    SECTION("read transaction sees the committed version") {
        REQUIRE(co_await cache_test_read(p, pidx, Via::ReadTx) == 0x11);
    }
    SECTION("write transaction sees the committed version") {
        REQUIRE(co_await cache_test_read(p, pidx, Via::WriteTx) == 0x11);
    }
    SECTION("only the newest version is kept once no reader needs older ones") {
        co_await cache_test_write(p, pidx, 0x22);
        co_await cache_test_write(p, pidx, 0x33);
        REQUIRE(find(p.versions.pages, pidx)->versions.length == 1);
        REQUIRE(p.versions.count == length(p.versions.pages));
        REQUIRE(co_await cache_test_read(p, pidx, Via::ReadTx) == 0x33);
    }

    co_await close_test_pager(p);
}

PAGER_TEST_CASE("a write transaction copies a page only once it writes it", "[plexdb.pager.cache]") {
    os::File f{os::file_tmp()};
    os::File f_wal{os::file_tmp()};
    Pager    pager;
    co_await cache_test_pager(pager, f, f_wal, pager::Config{});

    U64 idx = 0;
    {
        pager::WriteTx tx                    = co_await pager::begin_write(pager);
        idx                                  = co_await new_page(tx.handle);
        (co_await rwpage(tx.handle, idx))[0] = 1;
        co_await pager::commit(move(tx));
    }

    bool committed = GENERATE(true, false);
    {
        pager::WriteTx tx     = co_await pager::begin_write(pager);
        U64            before = pager.versions.count;
        const U8*      old    = co_await rpage(tx.handle, idx);
        CHECK(co_await rpage(tx.handle, idx) == old);
        CHECK(pager.versions.count == before);
        pager::validate(pager);

        U8* page = co_await rwpage(tx.handle, idx);
        CHECK(pager.versions.count == before + 1);
        CHECK(page[0] == 1);
        page[0] = 2;
        CHECK(old[0] == 1);
        CHECK(co_await rwpage(tx.handle, idx) == page);
        CHECK(co_await rpage(tx.handle, idx) == page);
        pager::validate(pager);

        if (committed) {
            co_await pager::commit(move(tx));
        } else {
            pager::rollback(tx);
        }
    }
    pager::validate(pager);

    pager::ReadTx read = co_await pager::begin_read(pager);
    CHECK((co_await rpage(read.handle, idx))[0] == (committed ? 2 : 1));
    pager::end(read);
    co_await close_test_pager(pager);
}

PAGER_TEST_CASE("a page read by the writer stays readable while others evict the cache", "[plexdb.pager.cache]") {
    constexpr U64 PAGES = 64;
    os::File      f{os::file_tmp()};
    os::File      f_wal{os::file_tmp()};
    Pager         pager;
    co_await cache_test_pager(pager, f, f_wal, pager::Config{});

    U64 pages[PAGES]{};
    {
        pager::WriteTx tx = co_await pager::begin_write(pager);
        for (U64 i = 0; i < PAGES; i++) {
            pages[i]                                  = co_await new_page(tx.handle);
            (co_await rwpage(tx.handle, pages[i]))[0] = U8(i);
        }
        co_await pager::commit(move(tx));
    }
    co_await pager::checkpoint(pager);
    pager.versions.limit = 4;

    pager::WriteTx tx = co_await pager::begin_write(pager);
    const U8*      held[PAGES / 2]{};
    for (U64 i = 0; i < PAGES / 2; i++) {
        held[i] = co_await rpage(tx.handle, pages[i]);
    }
    for (U64 round = 0; round < 10; round++) {
        pager::ReadTx read = co_await pager::begin_read(pager);
        for (U64 i = PAGES / 2; i < PAGES; i++) {
            CHECK((co_await rpage(read.handle, pages[i]))[0] == U8(i));
        }
        pager::end(read);
    }
    CHECK(length(pager.versions.pages) < PAGES);
    for (U64 i = 0; i < PAGES / 2; i++) {
        CHECK(held[i][0] == U8(i));
        CHECK(co_await rpage(tx.handle, pages[i]) == held[i]);
    }
    pager::validate(pager);
    pager::rollback(tx);
    co_await close_test_pager(pager);
}

PAGER_TEST_CASE("rollback discards private copies and leaves committed versions untouched", "[plexdb.pager.cache]") {
    os::File db{os::file_tmp()};
    os::File wal_f{os::file_tmp()};
    Pager    p;
    co_await cache_test_pager(p, db, wal_f, pager::Config{.checkpoint_interval = MAX_U64});
    U64 pidx              = co_await cache_test_write(p, 0, 0x11);
    U64 page_count_before = p.writer.extent;

    {
        pager::WriteTx tx = co_await pager::begin_write(p);
        os::memory_set(co_await rwpage(tx.handle, pidx), 0x99, CACHE_TEST_PAGE_SIZE);
        U64 created = co_await new_page(tx.handle);
        os::memory_set(co_await rwpage(tx.handle, created), 0x98, CACHE_TEST_PAGE_SIZE);
        pager::rollback(tx);
    }

    REQUIRE(length(p.writer.pages) == 0);
    REQUIRE(p.writer.extent == page_count_before);
    REQUIRE(co_await cache_test_read(p, pidx, Via::ReadTx) == 0x11);
    REQUIRE(co_await cache_test_read(p, pidx, Via::WriteTx) == 0x11);

    co_await close_test_pager(p);
}

PAGER_TEST_CASE("pages that cannot be evicted yet do not slow down later transactions", "[plexdb.pager.cache]") {
    constexpr U64 PAGES = 2000;
    constexpr U64 LIMIT = 8;
    os::File      db{os::file_tmp()};
    os::File      wal_f{os::file_tmp()};
    Pager         p;
    co_await cache_test_pager(p, db, wal_f, pager::Config{.checkpoint_interval = MAX_U64, .page_cache_pages = LIMIT});

    // its snapshot is older than every page written below, which pins them
    pager::ReadTx old = co_await pager::begin_read(p);
    {
        pager::WriteTx tx = co_await pager::begin_write(p);
        for (U64 i = 0; i < PAGES; i++) {
            co_await new_page(tx.handle);
        }
        co_await pager::commit(move(tx));
    }
    REQUIRE(length(p.versions.pages) > PAGES);

    for (U64 i = 0; i < 20; i++) {
        for (auto& pair : p.versions.pages) {
            pair.second.uses = 1;
        }
        pager::ReadTx tx = co_await pager::begin_read(p);
        pager::end(tx);
        // the sweep takes a use from each page it inspects
        U64 inspected = 0;
        for (const auto& pair : p.versions.pages) {
            inspected += U64(pair.second.uses == 0);
        }
        CHECK(inspected < 100);
    }

    pager::end(old);
    for (U64 i = 0; i < PAGES && length(p.versions.pages) > LIMIT; i++) {
        pager::ReadTx tx = co_await pager::begin_read(p);
        pager::end(tx);
    }
    CHECK(length(p.versions.pages) <= LIMIT);
    pager::validate(p);
    co_await close_test_pager(p);
}

PAGER_TEST_CASE("page cache eviction stays within its limit and keeps data correct", "[plexdb.pager.cache]") {
    os::File db{os::file_tmp()};
    os::File wal_f{os::file_tmp()};

    constexpr U64 LIMIT      = 8;
    constexpr U64 PAGE_COUNT = 40;

    SECTION("pages still in the WAL") {
        Pager p;
        co_await cache_test_pager(p, db, wal_f, pager::Config{.checkpoint_interval = MAX_U64, .page_cache_pages = LIMIT});
        U64 pages[PAGE_COUNT];
        for (U64 i = 0; i < PAGE_COUNT; i++) {
            pages[i] = co_await cache_test_write(p, 0, U8(i + 1));
            REQUIRE(length(p.versions.pages) <= LIMIT);
        }
        for (U64 i = 0; i < PAGE_COUNT; i++) {
            REQUIRE(co_await cache_test_read(p, pages[i], Via::ReadTx) == U8(i + 1));
            REQUIRE(length(p.versions.pages) <= LIMIT);
        }
        co_await close_test_pager(p);
    }
    SECTION("pages checkpointed into the db file") {
        Pager p;
        co_await cache_test_pager(p, db, wal_f, pager::Config{.checkpoint_interval = 3, .page_cache_pages = LIMIT});
        U64 pages[PAGE_COUNT];
        for (U64 i = 0; i < PAGE_COUNT; i++) {
            pages[i] = co_await cache_test_write(p, 0, U8(i + 1));
        }
        for (U64 i = 0; i < PAGE_COUNT; i++) {
            REQUIRE(co_await cache_test_read(p, pages[i], Via::WriteTx) == U8(i + 1));
        }
        co_await close_test_pager(p);
    }
}

PAGER_TEST_CASE("checkpoint interval is honoured with a WAL", "[plexdb.pager.cache]") {
    os::File db{os::file_tmp()};
    os::File wal_f{os::file_tmp()};
    Pager    p;
    co_await cache_test_pager(p, db, wal_f, pager::Config{.checkpoint_interval = 3});

    U64 pidx = co_await cache_test_write(p, 0, 0x01);
    co_await cache_test_write(p, pidx, 0x02);
    REQUIRE(p.storage.wals[p.storage.active].frame_count > 0);
    REQUIRE(p.checkpoint.commits_since == 2);

    // read-only transactions do not count towards the interval
    co_await cache_test_read(p, pidx, Via::ReadTx);
    co_await cache_test_read(p, pidx, Via::WriteTx);
    REQUIRE(p.checkpoint.commits_since == 2);

    co_await cache_test_write(p, pidx, 0x03);
    co_await settle();
    REQUIRE(p.storage.wals[p.storage.active].frame_count == 0);
    REQUIRE(p.checkpoint.commits_since == 0);

    co_await close_test_pager(p);

    Pager reopened;

    co_await open_test_pager(reopened, db, wal_f);
    REQUIRE(co_await cache_test_read(reopened, pidx, Via::ReadTx) == 0x03);
    co_await close_test_pager(reopened);
}

// ============================================================================
// Group commit
// ============================================================================
namespace {
    // A task started as a job, with somewhere for its result to land.
    template<typename T>
    struct Started {
        coroutine::JobSet job;
        T                 value{};
    };

    template<typename T>
    coroutine::Task<> store_into(coroutine::Task<T> task, T* out) {
        *out = co_await move(task);
    }

    template<typename T>
    void start_into(Started<T>& started, coroutine::Task<T> task) {
        coroutine::start(started.job, store_into(move(task), &started.value));
    }

    bool finished(const coroutine::JobSet& job) {
        return !coroutine::running(job);
    }

    coroutine::Task<> gc_write(Pager* p, U64 pidx, U8 fill) {
        pager::WriteTx tx = co_await pager::begin_write(*p);
        os::memory_set(co_await rwpage(tx.handle, pidx), fill, CACHE_TEST_PAGE_SIZE);
        co_await pager::commit(move(tx));
    }

    coroutine::Task<U8> gc_read(Pager* p, U64 pidx, Via via) {
        co_return co_await read_first_byte(*p, pidx, via);
    }

    coroutine::Task<DynamicArray<U64>> gc_setup(Pager& p, U64 count) {
        DynamicArray<U64> pages;
        for (U64 i = 0; i < count; i++) {
            push_back(pages, co_await cache_test_write(p, 0, 0x00));
        }
        co_return pages;
    }
}

PAGER_TEST_CASE("group commit: concurrent writers share an fsync and readers are not blocked", "[plexdb.pager.group_commit]") {
    SimStorage storage;
    os::Handle db    = sim_file(storage.disk, "db");
    os::Handle wal_f = sim_file(storage.disk, "wal");
    Pager      p;
    co_await cache_test_pager(p, db, wal_f, pager::Config{.checkpoint_interval = MAX_U64}, storage.ctx);
    auto pages = co_await gc_setup(p, 7);

    storage.io.history = {};
    storage.io.holds   = sim_ops(SimOpKind::Sync);
    U64 frames_before  = p.storage.wals[p.storage.active].frame_count;
    U64 durable_before = p.marks.durable;

    // first writer leads and blocks in its fsync; the rest publish into the next batch,
    // the last two writing the same page
    coroutine::JobSet writers;
    for (U64 i = 0; i < 8; i++) {
        U64 pidx = pages[min(i, U64(6))];
        coroutine::start(writers, gc_write(&p, pidx, U8(0x10 + i)));
        co_await settle();
    }
    REQUIRE(count_issued(storage.io, sim_ops(SimOpKind::Sync)) == 1);
    REQUIRE(p.marks.visible == durable_before + 8);
    REQUIRE(p.marks.durable == durable_before);
    REQUIRE(writers.count == 8);
    REQUIRE(!p.writer.lock.held);

    // a reader during the flush sees the durable state and never waits
    REQUIRE(co_await gc_read(&p, pages[0], Via::ReadTx) == 0x00);

    sim_release(storage.io);
    co_await settle();
    REQUIRE(writers.count == 0);
    REQUIRE(count_issued(storage.io, sim_ops(SimOpKind::Sync)) == 2);
    REQUIRE(p.marks.durable == durable_before + 8);
    // batch one: page 0; batch two: pages 1..6 once each, coalescing the two writes to page 6
    REQUIRE(p.storage.wals[p.storage.active].frame_count == frames_before + 1 + 6);

    for (U64 i = 0; i < 6; i++) {
        REQUIRE(co_await cache_test_read(p, pages[i], Via::ReadTx) == U8(0x10 + i));
    }
    REQUIRE(co_await cache_test_read(p, pages[6], Via::ReadTx) == 0x17);
    co_await close_test_pager(p);
}

PAGER_TEST_CASE("group commit: a writer returns once its batch is durable while later batches flush", "[plexdb.pager.group_commit]") {
    SimStorage storage;
    os::Handle db    = sim_file(storage.disk, "db");
    os::Handle wal_f = sim_file(storage.disk, "wal");
    Pager      p;
    co_await cache_test_pager(p, db, wal_f, pager::Config{.checkpoint_interval = MAX_U64}, storage.ctx);
    auto pages = co_await gc_setup(p, 2);

    storage.io.history = {};
    storage.io.holds   = sim_ops(SimOpKind::Sync);

    coroutine::JobSet first;
    coroutine::start(first, gc_write(&p, pages[0], 0x01));
    co_await settle();
    coroutine::JobSet second;
    coroutine::start(second, gc_write(&p, pages[1], 0x02));
    co_await settle();
    REQUIRE(storage.io.parked.length == 1);

    // release only the first batch's fsync; the flush moves on to the second batch and blocks
    sim_finish(storage.io);
    co_await settle();
    REQUIRE(finished(first));
    REQUIRE(!finished(second));
    REQUIRE(coroutine::running(p.commits.flusher));
    REQUIRE(storage.io.parked.length == 1);

    sim_release(storage.io);
    co_await settle();
    REQUIRE(finished(second));
    REQUIRE(!coroutine::running(p.commits.flusher));

    co_await close_test_pager(p);
}

namespace {
    // syncs and delays end on request
    struct SteppedPager {
        SimStorage        storage;
        Pager             pager;
        DynamicArray<U64> pages;
        coroutine::JobSet writers;
    };

    constexpr S64 STEPPED_FLUSH_US = 100;

    coroutine::Task<> open_stepped(SteppedPager* s) {
        os::Handle db  = sim_file(s->storage.disk, "db");
        os::Handle wal = sim_file(s->storage.disk, "wal");
        co_await cache_test_pager(s->pager, db, wal, pager::Config{.checkpoint_interval = MAX_U64}, s->storage.ctx);
        s->pages              = co_await gc_setup(s->pager, 4);
        s->storage.io.history = {};
        s->storage.io.holds   = [](const SimOp& op) {
            return op.kind == SimOpKind::Sync || op.kind == SimOpKind::Delay;
        };
    }

    U64 issued(const SteppedPager& s, SimOpKind kind) {
        return count_issued(s.storage.io, sim_ops(kind));
    }

    // `count` writers commit `after_us` from now
    coroutine::Task<> commit_stepped(SteppedPager* s, U64 count, S64 after_us) {
        s->storage.io.now_us += after_us;
        for (U64 i = 0; i < count; i++) {
            coroutine::start(s->writers, gc_write(&s->pager, s->pages[i], 0x01));
            co_await settle();
        }
    }

    // ends the latest `kind`, `after_us` from now
    coroutine::Task<> end_stepped(SteppedPager* s, SimOpKind kind, S64 after_us) {
        SimIo& io   = s->storage.io;
        U64    last = io.parked.length - 1;
        REQUIRE(io.history.ops[io.parked[last].op].kind == kind);
        io.now_us += after_us;
        sim_finish(io, last);
        co_await settle();
    }
}

PAGER_TEST_CASE("group commit: a flush waits for as many writers as it was worth waiting for last time", "[plexdb.pager.group_commit]") {
    SteppedPager s;
    co_await open_stepped(&s);

    // no measurements yet: no wait
    co_await commit_stepped(&s, 1, 10 * STEPPED_FLUSH_US);
    co_await commit_stepped(&s, 4, 0);
    co_await end_stepped(&s, SimOpKind::Sync, STEPPED_FLUSH_US);
    REQUIRE(issued(s, SimOpKind::Sync) == 2);
    co_await end_stepped(&s, SimOpKind::Sync, STEPPED_FLUSH_US);
    REQUIRE(s.writers.count == 0);
    REQUIRE(issued(s, SimOpKind::Delay) == 0);

    // all four return soon, split over two flushes: the second waits
    co_await commit_stepped(&s, 4, 10);
    co_await end_stepped(&s, SimOpKind::Sync, STEPPED_FLUSH_US);
    REQUIRE(s.writers.count == 3);
    REQUIRE(issued(s, SimOpKind::Sync) == 3);
    REQUIRE(issued(s, SimOpKind::Delay) == 1);
    co_await commit_stepped(&s, 1, 10);
    REQUIRE(issued(s, SimOpKind::Sync) == 4);
    co_await end_stepped(&s, SimOpKind::Sync, STEPPED_FLUSH_US);
    REQUIRE(s.writers.count == 0);

    // one never returns: the wait ends after one flush duration
    co_await commit_stepped(&s, 3, 10);
    REQUIRE(issued(s, SimOpKind::Sync) == 4);
    REQUIRE(issued(s, SimOpKind::Delay) == 2);
    const SimIo& io = s.storage.io;
    REQUIRE(io.history.ops[io.parked[io.parked.length - 1].op].range.end == STEPPED_FLUSH_US - 10);
    co_await end_stepped(&s, SimOpKind::Delay, STEPPED_FLUSH_US - 10);
    REQUIRE(issued(s, SimOpKind::Sync) == 5);
    co_await end_stepped(&s, SimOpKind::Sync, STEPPED_FLUSH_US);
    REQUIRE(s.writers.count == 0);

    // three of four returned: waits for two of three
    co_await commit_stepped(&s, 1, 10);
    REQUIRE(issued(s, SimOpKind::Sync) == 5);
    co_await commit_stepped(&s, 1, 0);
    REQUIRE(issued(s, SimOpKind::Sync) == 6);
    co_await end_stepped(&s, SimOpKind::Sync, STEPPED_FLUSH_US);
    REQUIRE(s.writers.count == 0);

    // returns slower than a flush: no wait
    for (S64 after_us : {STEPPED_FLUSH_US, S64(10)}) {
        U64 syncs  = issued(s, SimOpKind::Sync);
        U64 delays = issued(s, SimOpKind::Delay);
        co_await commit_stepped(&s, 1, after_us);
        CHECK(issued(s, SimOpKind::Sync) == syncs + 1);
        CHECK(issued(s, SimOpKind::Delay) == delays);
        co_await end_stepped(&s, SimOpKind::Sync, STEPPED_FLUSH_US);
    }

    sim_release(s.storage.io);
    co_await settle();
    REQUIRE(s.writers.count == 0);
    pager::validate(s.pager);
    co_await close_test_pager(s.pager);
}

PAGER_TEST_CASE("group commit: a stalled flush does not lengthen the next wait", "[plexdb.pager.group_commit]") {
    SteppedPager s;
    co_await open_stepped(&s);
    const SimIo& io = s.storage.io;

    // two writers that return soon: waits for both
    co_await commit_stepped(&s, 1, 10 * STEPPED_FLUSH_US);
    co_await commit_stepped(&s, 2, 0);
    co_await end_stepped(&s, SimOpKind::Sync, STEPPED_FLUSH_US);
    co_await end_stepped(&s, SimOpKind::Sync, STEPPED_FLUSH_US);
    co_await commit_stepped(&s, 2, 10);
    co_await end_stepped(&s, SimOpKind::Sync, STEPPED_FLUSH_US);
    co_await commit_stepped(&s, 1, 10);
    co_await end_stepped(&s, SimOpKind::Sync, 100 * STEPPED_FLUSH_US);
    REQUIRE(s.writers.count == 0);

    U64 delays = issued(s, SimOpKind::Delay);
    co_await commit_stepped(&s, 1, 10);
    REQUIRE(issued(s, SimOpKind::Delay) == delays + 1);
    CHECK(io.history.ops[io.parked[io.parked.length - 1].op].range.end == STEPPED_FLUSH_US - 10);

    sim_release(s.storage.io);
    co_await settle();
    REQUIRE(s.writers.count == 0);
    pager::validate(s.pager);
    co_await close_test_pager(s.pager);
}

PAGER_TEST_CASE("a checkpoint starts once the WAL holds its limit", "[plexdb.pager.checkpoint]") {
    os::File db{os::file_tmp()};
    os::File wal_f{os::file_tmp()};
    Pager    p;
    co_await cache_test_pager(p, db, wal_f, pager::Config{.checkpoint_wal_bytes = 20 * CACHE_TEST_PAGE_SIZE});
    U64 page       = co_await cache_test_write(p, 0, 0x00);
    U64 generation = p.storage.wals[p.storage.active].header.generation;

    U64 writes = 0;
    while (p.storage.wals[p.storage.active].header.generation == generation && writes < 100) {
        co_await cache_test_write(p, page, U8(writes));
        writes++;
    }
    CHECK(writes > 1);
    CHECK(writes < 20);
    CHECK(co_await cache_test_read(p, page, Via::ReadTx) == U8(writes - 1));
    co_await close_test_pager(p);
}

PAGER_TEST_CASE("group commit: a writer that writes nothing waits for the batch it read", "[plexdb.pager.group_commit]") {
    SimStorage storage;
    os::Handle db    = sim_file(storage.disk, "db");
    os::Handle wal_f = sim_file(storage.disk, "wal");
    Pager      p;
    co_await cache_test_pager(p, db, wal_f, pager::Config{.checkpoint_interval = MAX_U64}, storage.ctx);
    auto pages = co_await gc_setup(p, 1);

    storage.io.history = {};
    storage.io.holds   = sim_ops(SimOpKind::Sync);

    coroutine::JobSet writer;
    coroutine::start(writer, gc_write(&p, pages[0], 0x42));
    co_await settle();
    REQUIRE(!finished(writer));

    Started<U8> noop_writer;
    start_into(noop_writer, gc_read(&p, pages[0], Via::WriteTx));
    co_await settle();
    REQUIRE(!finished(noop_writer.job));

    REQUIRE(co_await gc_read(&p, pages[0], Via::ReadTx) == 0x00);

    sim_release(storage.io);
    co_await settle();
    REQUIRE(finished(writer));
    REQUIRE(finished(noop_writer.job));
    REQUIRE(noop_writer.value == 0x42);
    REQUIRE(count_issued(storage.io, sim_ops(SimOpKind::Sync)) == 1);

    co_await close_test_pager(p);
}

namespace {
    coroutine::Task<> gc_write_and_abort(Pager* p, U64 pidx, U8 fill) {
        pager::WriteTx tx = co_await pager::begin_write(*p);
        os::memory_set(co_await rwpage(tx.handle, pidx), fill, CACHE_TEST_PAGE_SIZE);
        co_await pager::abort(move(tx));
    }
}

PAGER_TEST_CASE("transactions: a commit becomes visible to new readers at its next_commit_seq", "[plexdb.pager.tx]") {
    os::File db{os::file_tmp()};
    os::File wal_f{os::file_tmp()};
    Pager    p;
    co_await cache_test_pager(p, db, wal_f, pager::Config{.checkpoint_interval = MAX_U64});
    auto pages = co_await gc_setup(p, 1);

    pager::ReadTx  before = co_await pager::begin_read(p);
    pager::WriteTx tx     = co_await pager::begin_write(p);
    U64            seq    = pager::next_commit_seq(tx);
    REQUIRE(pager::read_snapshot(before) < seq);
    os::memory_set(co_await rwpage(tx.handle, pages[0]), 0x31, CACHE_TEST_PAGE_SIZE);
    co_await pager::commit(move(tx));
    REQUIRE(pager::oldest_snapshot(p) == pager::read_snapshot(before));

    pager::ReadTx after = co_await pager::begin_read(p);
    REQUIRE(pager::read_snapshot(after) == seq);
    REQUIRE((co_await rpage(before.handle, pages[0]))[0] == 0x00);
    REQUIRE((co_await rpage(after.handle, pages[0]))[0] == 0x31);
    pager::end(before);
    REQUIRE(pager::oldest_snapshot(p) == seq);
    pager::end(after);
    co_await close_test_pager(p);
}

PAGER_TEST_CASE("transactions: dropping a write transaction rolls it back and frees the writer lock", "[plexdb.pager.tx]") {
    os::File db{os::file_tmp()};
    os::File wal_f{os::file_tmp()};
    Pager    p;
    co_await cache_test_pager(p, db, wal_f, pager::Config{.checkpoint_interval = MAX_U64});
    auto pages = co_await gc_setup(p, 1);

    {
        pager::WriteTx tx = co_await pager::begin_write(p);
        os::memory_set(co_await rwpage(tx.handle, pages[0]), 0x5A, CACHE_TEST_PAGE_SIZE);
        pager::WriteTx moved = move(tx);
        REQUIRE(!pager::active(tx));
        REQUIRE(pager::active(moved));
    }
    REQUIRE(!p.writer.lock.held);
    REQUIRE(co_await read_first_byte(p, pages[0], Via::WriteTx) == 0x00);
    REQUIRE(co_await read_first_byte(p, pages[0], Via::ReadTx) == 0x00);

    co_await close_test_pager(p);
}

PAGER_TEST_CASE("transactions: dropping a read transaction frees its reader slot", "[plexdb.pager.tx]") {
    os::File db{os::file_tmp()};
    os::File wal_f{os::file_tmp()};
    Pager    p;
    co_await cache_test_pager(p, db, wal_f, pager::Config{.checkpoint_interval = MAX_U64});

    {
        pager::ReadTx tx = co_await pager::begin_read(p);
        REQUIRE(p.readers.active.length == 1);
    }
    REQUIRE(p.readers.active.length == 0);

    co_await close_test_pager(p);
}

PAGER_TEST_CASE("group commit: an aborted writer discards its writes and waits for the batch it read", "[plexdb.pager.group_commit]") {
    SimStorage storage;
    os::Handle db    = sim_file(storage.disk, "db");
    os::Handle wal_f = sim_file(storage.disk, "wal");
    Pager      p;
    co_await cache_test_pager(p, db, wal_f, pager::Config{.checkpoint_interval = MAX_U64}, storage.ctx);
    auto pages = co_await gc_setup(p, 2);

    storage.io.history = {};
    storage.io.holds   = sim_ops(SimOpKind::Sync);

    coroutine::JobSet writer;
    coroutine::start(writer, gc_write(&p, pages[0], 0x42));
    co_await settle();
    coroutine::JobSet aborted;
    coroutine::start(aborted, gc_write_and_abort(&p, pages[1], 0x43));
    co_await settle();
    REQUIRE(!finished(aborted));
    REQUIRE(!p.writer.lock.held);

    sim_release(storage.io);
    co_await settle();
    REQUIRE(finished(writer));
    REQUIRE(finished(aborted));
    REQUIRE(count_issued(storage.io, sim_ops(SimOpKind::Sync)) == 1);

    REQUIRE(co_await cache_test_read(p, pages[1], Via::ReadTx) == 0x00);
    co_await close_test_pager(p);
}

PAGER_TEST_CASE("group commit: checkpoint during concurrent transactions keeps data correct", "[plexdb.pager.group_commit]") {
    SimStorage storage;
    os::Handle db    = sim_file(storage.disk, "db");
    os::Handle wal_f = sim_file(storage.disk, "wal");
    Pager      p;
    co_await cache_test_pager(p, db, wal_f, pager::Config{.checkpoint_interval = 4, .page_cache_pages = 4}, storage.ctx);
    auto pages = co_await gc_setup(p, 12);

    for (U64 round = 0; round < 6; round++) {
        coroutine::JobSet writers;
        storage.io.holds = sim_ops(SimOpKind::Sync);
        for (U64 i = 0; i < pages.length; i++) {
            coroutine::start(writers, gc_write(&p, pages[i], U8(round * 16 + i)));
            co_await settle();
        }
        REQUIRE(co_await gc_read(&p, pages[round], Via::ReadTx) == U8(round == 0 ? 0 : (round - 1) * 16 + round));
        sim_release(storage.io);
        co_await settle();
        REQUIRE(writers.count == 0);
    }

    for (U64 i = 0; i < pages.length; i++) {
        REQUIRE(co_await cache_test_read(p, pages[i], Via::ReadTx) == U8(5 * 16 + i));
    }
    pager::validate(p);
    co_await close_test_pager(p);

    Pager reopened;

    co_await open_test_pager(reopened, {.db = db, .wal = {wal_f}, .config = TEST_PAGER_CONFIG}, storage.ctx);
    for (U64 i = 0; i < pages.length; i++) {
        REQUIRE(co_await cache_test_read(reopened, pages[i], Via::ReadTx) == U8(5 * 16 + i));
    }
    co_await close_test_pager(reopened);
}

// ============================================================================
// Concurrent readers
// ============================================================================
PAGER_TEST_CASE("a scan does not evict the pages other transactions use", "[plexdb.pager.cache]") {
    constexpr U64 LIMIT = 40;
    constexpr U64 HOT   = 20;
    constexpr U64 COLD  = 400;
    os::File      db{os::file_tmp()};
    os::File      wal_f{os::file_tmp()};
    Pager         p;
    co_await cache_test_pager(p, db, wal_f, pager::Config{.page_cache_pages = LIMIT});
    auto pages  = co_await gc_setup(p, HOT + COLD);
    auto cached = [&] {
        U64 count = 0;
        for (U64 i = 0; i < HOT; i++) {
            count += U64(find(p.versions.pages, pages[i]) != nullptr);
        }
        return count;
    };
    for (U64 round = 0; round < 4; round++) {
        for (U64 i = 0; i < HOT; i++) {
            co_await cache_test_read(p, pages[i], Via::ReadTx);
        }
    }
    REQUIRE(cached() == HOT);

    SECTION("read by one transaction, several times each") {
        pager::ReadTx scan = co_await pager::begin_read(p);
        for (U64 i = 0; i < COLD; i++) {
            co_await rpage(scan.handle, pages[HOT + i]);
            co_await rpage(scan.handle, pages[HOT + i]);
        }
        pager::end(scan);
    }
    SECTION("read by a transaction each") {
        for (U64 i = 0; i < COLD; i++) {
            co_await cache_test_read(p, pages[HOT + i], Via::ReadTx);
        }
    }
    for (U64 i = 0; i < COLD; i++) {
        pager::ReadTx tx = co_await pager::begin_read(p);
        pager::end(tx);
    }
    CHECK(length(p.versions.pages) <= LIMIT);
    CHECK(cached() == HOT);
    pager::validate(p);
    co_await close_test_pager(p);
}

PAGER_TEST_CASE("read transactions keep their own snapshot while writers commit and evict", "[plexdb.pager.readers]") {
    os::File db{os::file_tmp()};
    os::File wal_f{os::file_tmp()};
    Pager    p;
    co_await cache_test_pager(p, db, wal_f, pager::Config{.checkpoint_interval = 3, .page_cache_pages = 2});
    auto pages = co_await gc_setup(p, 6);
    co_await cache_test_write(p, pages[5], 0x55);

    pager::ReadTx old_reader = co_await pager::begin_read(p);
    const U8*     held       = co_await rpage(old_reader.handle, pages[0]);
    REQUIRE(held[0] == 0x00);
    // never written again, so its cache entry can be evicted while this pointer is held
    const U8* held_unchanged = co_await rpage(old_reader.handle, pages[5]);

    co_await cache_test_write(p, pages[0], 0x01);

    pager::ReadTx new_reader = co_await pager::begin_read(p);
    REQUIRE((co_await rpage(new_reader.handle, pages[0]))[0] == 0x01);

    // enough writes to evict pages[5] from the cache, reuse its memory, and checkpoint
    for (U64 round = 0; round < 3; round++) {
        for (U64 i = 1; i < 5; i++) {
            co_await cache_test_write(p, pages[i], U8(0x10 + i));
        }
    }

    // the pointer handed out before the writes is still the old snapshot's bytes
    for (U64 i = 0; i < CACHE_TEST_PAGE_SIZE; i++) {
        REQUIRE(held[i] == 0x00);
        REQUIRE(held_unchanged[i] == 0x55);
    }
    REQUIRE((co_await rpage(old_reader.handle, pages[0]))[0] == 0x00);
    REQUIRE((co_await rpage(old_reader.handle, pages[3]))[0] == 0x00);
    REQUIRE((co_await rpage(new_reader.handle, pages[3]))[0] == 0x00);

    pager::end(old_reader);
    pager::end(new_reader);
    REQUIRE(co_await cache_test_read(p, pages[0], Via::ReadTx) == 0x01);
    REQUIRE(co_await cache_test_read(p, pages[3], Via::ReadTx) == 0x13);
    pager::validate(p);
    co_await close_test_pager(p);
}

PAGER_TEST_CASE("only the versions a snapshot selects are kept while old readers run", "[plexdb.pager.readers]") {
    os::File db{os::file_tmp()};
    os::File wal_f{os::file_tmp()};
    Pager    p;
    co_await cache_test_pager(p, db, wal_f, pager::Config{});
    auto pages  = co_await gc_setup(p, 1);
    U64  before = p.versions.count;

    std::vector<pager::ReadTx> readers;
    for (U8 round = 0; round < 3; round++) {
        readers.push_back(co_await pager::begin_read(p));
        for (U8 i = 1; i <= 20; i++) {
            co_await cache_test_write(p, pages[0], U8(round * 20 + i));
        }
    }
    CHECK(p.versions.count <= before + readers.size());
    for (U8 round = 0; round < 3; round++) {
        CHECK((co_await rpage(readers[round].handle, pages[0]))[0] == round * 20);
    }
    // the one in the middle first
    pager::end(readers[1]);
    co_await cache_test_write(p, pages[0], 61);
    CHECK(p.versions.count <= before + readers.size() - 1);
    CHECK((co_await rpage(readers[0].handle, pages[0]))[0] == 0);
    CHECK((co_await rpage(readers[2].handle, pages[0]))[0] == 40);
    readers.clear();
    co_await cache_test_write(p, pages[0], 62);
    CHECK(p.versions.count == before);
    pager::validate(p);
    co_await close_test_pager(p);
}

// ============================================================================
// Transactions
// ============================================================================

PAGER_TEST_CASE("begin and commit writes data to disk", "[plexdb.pager.transaction]") {
    os::File f{os::file_tmp()};
    os::File f_wal{os::file_tmp()};
    REQUIRE(!os::is_zero_handle(f));

    U64 page_size = 128;
    U64 pidx;
    U8  data[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

    {
        Pager pager;
        co_await create_test_pager(pager, f, f_wal, page_size);
        pager::WriteTx tx = co_await pager::begin_write(pager);
        pidx              = co_await new_page(tx.handle);
        os::memory_copy(co_await rwpage(tx.handle, pidx), data, sizeof(data));
        co_await pager::commit(move(tx));
        co_await close_test_pager(pager);
    }

    {
        Pager pager;
        co_await open_test_pager(pager, f, f_wal);
        pager::WriteTx tx = co_await pager::begin_write(pager);
        const U8*      rb = co_await rpage(tx.handle, pidx);
        for (U64 i = 0; i < sizeof(data); i++) {
            REQUIRE(rb[i] == data[i]);
        }
        co_await pager::commit(move(tx));
        co_await close_test_pager(pager);
    }
}

PAGER_TEST_CASE("rollback without WAL discards writes and restores page_count", "[plexdb.pager.transaction]") {
    os::File f{os::file_tmp()};
    os::File f_wal{os::file_tmp()};
    REQUIRE(!os::is_zero_handle(f));

    U64 page_size = 128;
    U64 pidx;
    U8  original[8] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x11, 0x22};

    {
        Pager pager;
        co_await create_test_pager(pager, f, f_wal, page_size);
        pager::WriteTx tx = co_await pager::begin_write(pager);
        pidx              = co_await new_page(tx.handle);
        os::memory_copy(co_await rwpage(tx.handle, pidx), original, sizeof(original));
        co_await pager::commit(move(tx));
        co_await close_test_pager(pager);
    }

    {
        Pager pager;
        co_await open_test_pager(pager, f, f_wal);
        U64 count_before = pager.writer.extent;

        pager::WriteTx tx = co_await pager::begin_write(pager);
        co_await new_page(tx.handle);
        U8 modified[8] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
        os::memory_copy(co_await rwpage(tx.handle, pidx), modified, sizeof(modified));
        pager::rollback(tx);

        REQUIRE(pager.writer.extent == count_before);
        co_await close_test_pager(pager);
    }

    {
        Pager pager;
        co_await open_test_pager(pager, f, f_wal);
        pager::WriteTx tx = co_await pager::begin_write(pager);
        const U8*      rb = co_await rpage(tx.handle, pidx);
        for (U64 i = 0; i < sizeof(original); i++) {
            REQUIRE(rb[i] == original[i]);
        }
        co_await pager::commit(move(tx));
        co_await close_test_pager(pager);
    }
}

PAGER_TEST_CASE("multiple sequential transactions without WAL all persist", "[plexdb.pager.transaction]") {
    os::File f{os::file_tmp()};
    os::File f_wal{os::file_tmp()};
    REQUIRE(!os::is_zero_handle(f));

    U64 page_size = 128;
    U64 p1, p2;
    U8  data1[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    U8  data2[8] = {9, 10, 11, 12, 13, 14, 15, 16};

    {
        Pager pager;
        co_await create_test_pager(pager, f, f_wal, page_size);
        {
            pager::WriteTx tx = co_await pager::begin_write(pager);
            p1                = co_await new_page(tx.handle);
            os::memory_copy(co_await rwpage(tx.handle, p1), data1, sizeof(data1));
            co_await pager::commit(move(tx));
        }

        {
            pager::WriteTx tx = co_await pager::begin_write(pager);
            p2                = co_await new_page(tx.handle);
            os::memory_copy(co_await rwpage(tx.handle, p2), data2, sizeof(data2));
            co_await pager::commit(move(tx));
        }

        co_await close_test_pager(pager);
    }

    {
        Pager pager;
        co_await open_test_pager(pager, f, f_wal);
        pager::WriteTx tx  = co_await pager::begin_write(pager);
        const U8*      rb1 = co_await rpage(tx.handle, p1);
        for (U64 i = 0; i < sizeof(data1); i++) {
            REQUIRE(rb1[i] == data1[i]);
        }
        const U8* rb2 = co_await rpage(tx.handle, p2);
        for (U64 i = 0; i < sizeof(data2); i++) {
            REQUIRE(rb2[i] == data2[i]);
        }
        co_await pager::commit(move(tx));
        co_await close_test_pager(pager);
    }
}

PAGER_TEST_CASE("rollback with WAL discards in-memory writes", "[plexdb.pager.transaction]") {
    os::Handle pid      = os::process_get_handle();
    auto       db_path  = fmt("/tmp/plexdb_txn::wrollback_%" PRIu64 "_db", pid.u64[0]);
    auto       wal_path = fmt("/tmp/plexdb_txn::wrollback_%" PRIu64 "_wal", pid.u64[0]);

    if (os::file_exists(db_path)) {
        os::file_delete(db_path);
    }
    if (os::file_exists(wal_path)) {
        os::file_delete(wal_path);
    }

    U64 page_size = 128;
    U64 pidx;
    U8  original[8] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x11, 0x22};

    {
        os::Handle db  = os::file_open(db_path);
        os::Handle wal = os::file_open(wal_path);
        {
            Pager p;
            co_await create_test_pager(p, db, wal, page_size);
            pager::WriteTx tx = co_await pager::begin_write(p);
            pidx              = co_await new_page(tx.handle);
            os::memory_copy(co_await rwpage(tx.handle, pidx), original, sizeof(original));
            co_await pager::commit(move(tx));
            co_await close_test_pager(p);
        }
        os::file_close(db);
        os::file_close(wal);
    }

    {
        os::Handle db  = os::file_open(db_path);
        os::Handle wal = os::file_open(wal_path);
        {
            Pager p;
            co_await open_test_pager(p, db, wal);
            U8             modified[8] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
            pager::WriteTx tx          = co_await pager::begin_write(p);
            os::memory_copy(co_await rwpage(tx.handle, pidx), modified, sizeof(modified));
            pager::rollback(tx);
            co_await close_test_pager(p);
        }
        os::file_close(db);
        os::file_close(wal);
    }

    {
        os::Handle db  = os::file_open(db_path);
        os::Handle wal = os::file_open(wal_path);
        {
            Pager p;
            co_await open_test_pager(p, db, wal);
            pager::WriteTx tx = co_await pager::begin_write(p);
            const U8*      rb = co_await rpage(tx.handle, pidx);
            for (U64 i = 0; i < sizeof(original); i++) {
                REQUIRE(rb[i] == original[i]);
            }
            co_await pager::commit(move(tx));
            co_await close_test_pager(p);
        }
        os::file_close(db);
        os::file_close(wal);
    }

    os::file_delete(db_path);
    os::file_delete(wal_path);
}

PAGER_TEST_CASE("multiple sequential WAL transactions all persist", "[plexdb.pager.transaction]") {
    os::Handle pid      = os::process_get_handle();
    auto       db_path  = fmt("/tmp/plexdb_txn::wmulti_%" PRIu64 "_db", pid.u64[0]);
    auto       wal_path = fmt("/tmp/plexdb_txn::wmulti_%" PRIu64 "_wal", pid.u64[0]);

    if (os::file_exists(db_path)) {
        os::file_delete(db_path);
    }
    if (os::file_exists(wal_path)) {
        os::file_delete(wal_path);
    }

    U64 page_size = 128;
    U64 p1, p2;
    U8  data1[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    U8  data2[8] = {9, 10, 11, 12, 13, 14, 15, 16};

    {
        os::Handle db  = os::file_open(db_path);
        os::Handle wal = os::file_open(wal_path);
        {
            Pager p;
            co_await create_test_pager(p, db, wal, page_size);
            {
                pager::WriteTx tx = co_await pager::begin_write(p);
                p1                = co_await new_page(tx.handle);
                os::memory_copy(co_await rwpage(tx.handle, p1), data1, sizeof(data1));
                co_await pager::commit(move(tx));
            }

            {
                pager::WriteTx tx = co_await pager::begin_write(p);
                p2                = co_await new_page(tx.handle);
                os::memory_copy(co_await rwpage(tx.handle, p2), data2, sizeof(data2));
                co_await pager::commit(move(tx));
            }

            co_await close_test_pager(p);
        }
        os::file_close(db);
        os::file_close(wal);
    }

    {
        os::Handle db  = os::file_open(db_path);
        os::Handle wal = os::file_open(wal_path);
        {
            Pager p;
            co_await open_test_pager(p, db, wal);
            pager::WriteTx tx  = co_await pager::begin_write(p);
            const U8*      rb1 = co_await rpage(tx.handle, p1);
            for (U64 i = 0; i < sizeof(data1); i++) {
                REQUIRE(rb1[i] == data1[i]);
            }
            const U8* rb2 = co_await rpage(tx.handle, p2);
            for (U64 i = 0; i < sizeof(data2); i++) {
                REQUIRE(rb2[i] == data2[i]);
            }
            co_await pager::commit(move(tx));
            co_await close_test_pager(p);
        }
        os::file_close(db);
        os::file_close(wal);
    }

    os::file_delete(db_path);
    os::file_delete(wal_path);
}

// ============================================================================
// Concurrent transaction tests
// ============================================================================

PAGER_TEST_CASE("concurrent begin_transaction serializes second writer via queue", "[plexdb.pager.transaction]") {
    os::File f{os::file_tmp()};
    os::File f_wal{os::file_tmp()};
    REQUIRE(!os::is_zero_handle(f));

    U64   page_size = 128;
    Pager pager;
    co_await create_test_pager(pager, f, f_wal, page_size);
    // yield_point lets task1 pause mid-transaction
    coroutine::WaitQueue yield_point;

    // Task1: begin transaction, allocate a page, then pause (simulating a long operation),
    // then commit.
    // @note task1_fn must outlive task1: a coroutine lambda's frame keeps referencing its
    // [&]-captured closure on every resume, so an immediately-invoked lambda temporary
    // would dangle after the first one.
    auto task1_fn = [&]() -> coroutine::Task<U64> {
        pager::WriteTx tx = co_await pager::begin_write(pager);
        U64            p1 = co_await pager::new_page(tx.handle);
        // Pause mid-transaction so task2 can attempt to begin_transaction
        co_await coroutine::wait(yield_point);
        co_await pager::commit(move(tx));
        co_return p1;
    };

    // Task2: begin transaction (should queue because task1 holds it), allocate a page, commit.
    U64  p2       = 0;
    auto task2_fn = [&]() -> coroutine::Task<> {
        pager::WriteTx tx = co_await pager::begin_write(pager);
        p2                = co_await pager::new_page(tx.handle);
        co_await pager::commit(move(tx));
    };

    // Run task1 until it pauses at the artificial yield inside the transaction
    Started<U64> task1;
    start_into(task1, task1_fn());
    co_await settle();
    REQUIRE(!finished(task1.job));
    REQUIRE(pager.writer.lock.held);

    // Run task2: it tries to begin_transaction, finds it active, and queues
    coroutine::JobSet task2;
    coroutine::start(task2, task2_fn());
    co_await settle();
    REQUIRE(!finished(task2));
    REQUIRE(coroutine::waiter_count(pager.writer.lock.waiters) == 1);

    // Wake task1 via yield_point: task1 commits, which hands the lock to task2
    coroutine::wake_all(yield_point);
    co_await settle();

    REQUIRE(finished(task1.job));
    REQUIRE(finished(task2));
    REQUIRE(task1.value > 0);
    REQUIRE(p2 > 0);
    REQUIRE(!pager.writer.lock.held);
    REQUIRE(coroutine::empty(pager.writer.lock.waiters));

    co_await close_test_pager(pager);
    co_return;
}

// ============================================================================
// WAL frame coalescing (append_frames)
// ============================================================================

PAGER_TEST_CASE("wal::append_frames coalesces a multi-page batch and round-trips through read_page", "[plexdb.pager.wal]") {
    os::File f{os::file_tmp()};
    REQUIRE(!os::is_zero_handle(f));

    U64 page_size = 64;
    Wal wal       = co_await create_test_wal(f, page_size);

    aio::FileIOContext ctx = aio::create_sync_file_io_context();

    U8 page_a[64];
    U8 page_b[64];
    U8 page_c[64];
    U8 page_d[64];
    U8 page_e[64];
    os::memory_set(page_e, 0xEE, page_size);
    os::memory_set(page_a, 0xAA, page_size);
    os::memory_set(page_b, 0xBB, page_size);
    os::memory_set(page_c, 0xCC, page_size);
    os::memory_set(page_d, 0xDD, page_size);

    wal::PageWrite writes[5] = {
        {.page_idx = 1, .data = page_a},
        {.page_idx = 2, .data = page_b},
        {.page_idx = 7, .data = page_e},
        {.page_idx = 3, .data = page_c},
        {.page_idx = 4, .data = page_d},
    };

    co_await wal::append_frames(wal, ctx, TArrayView<const wal::PageWrite>{writes, 5});

    REQUIRE(wal.frame_count == 5);

    for (U64 write_idx = 0; write_idx < 5; write_idx++) {
        REQUIRE(wal.pending[write_idx].page_idx == writes[write_idx].page_idx);
        U8 buf[64] = {};
        co_await wal::read_page(wal, ctx, writes[write_idx].page_idx, wal::LoggedPage{.frame = wal.pending[write_idx].frame, .changes = {}}, buf);
        REQUIRE(os::memory_compare(buf, writes[write_idx].data, page_size) == 0);
    }
}

TEST_CASE("benchmark: wal::append_frames coalesced vs per-frame writes", "[plexdb.pager.wal][!benchmark]") {
    constexpr U64 page_size = 4096;

    for (U64 n : {1_u64, 5_u64, 20_u64, 100_u64}) {
        DYNAMIC_SECTION("N=" << n) {
            os::File f{os::file_tmp()};
            REQUIRE(!os::is_zero_handle(f));
            Wal                wal = run_test_task(create_test_wal(f, page_size));
            aio::FileIOContext ctx = aio::create_sync_file_io_context();

            std::vector<std::vector<U8>> page_storage(n, std::vector<U8>(page_size, 0xAB));
            std::vector<wal::PageWrite>  writes(n);
            for (U64 i = 0; i < n; i++) {
                writes[i] = wal::PageWrite{.page_idx = i + 1, .data = page_storage[i].data()};
            }

            BENCHMARK_ADVANCED("N separate single-frame append_frames calls")(Catch::Benchmark::Chronometer meter) {
                meter.measure([&](int) {
                    for (U64 write_idx = 0; write_idx < n; write_idx++) {
                        wal::PageWrite single[1] = {writes[write_idx]};
                        run_test_task(wal::append_frames(wal, ctx, TArrayView<const wal::PageWrite>{single, 1}));
                    }
                });
            };
            BENCHMARK_ADVANCED("one coalesced append_frames(N) call")(Catch::Benchmark::Chronometer meter) {
                meter.measure([&](int) {
                    run_test_task(wal::append_frames(wal, ctx, TArrayView<const wal::PageWrite>{writes.data(), n}));
                });
            };
        }
    }
}

TEST_CASE("benchmark: checkpoint serial vs concurrent page writes", "[plexdb.pager.transaction][!benchmark]") {
    constexpr U64 page_size = 4096;

    for (U64 n : {1_u64, 5_u64, 20_u64, 100_u64}) {
        DYNAMIC_SECTION("N=" << n) {
            os::File db{os::file_tmp()};
            os::File wal_f{os::file_tmp()};
            REQUIRE(!os::is_zero_handle(db));
            REQUIRE(!os::is_zero_handle(wal_f));

            Pager pager;

            run_test_task(create_test_pager(pager, db, wal_f, page_size));
            pager.writer.extent = n + 1;

            std::vector<std::vector<U8>> page_storage(n, std::vector<U8>(page_size, 0xCD));
            std::vector<wal::PageWrite>  writes(n);
            for (U64 i = 0; i < n; i++) {
                writes[i] = wal::PageWrite{.page_idx = i + 1, .data = page_storage[i].data()};
            }

            auto reload_wal_index = [&]() {
                clear(pager.storage.wals[pager.storage.active].wal_index);
                run_test_task(wal::commit(pager.storage.wals[pager.storage.active], g_test_sync_file_io_ctx, TArrayView<const wal::PageWrite>{writes.data(), n}, 0));
            };

            // Sequential one-write-at-a-time checkpoint, for comparison against
            // pager::checkpoint below — includes the same finalize steps
            // (resize/sync/wal::reset) so the comparison isn't skewed by omitting
            // an fsync.
            auto checkpoint_serial = [&]() -> coroutine::Task<> {
                aio::FileIOContext& ctx = *pager.storage.io;
                for (auto& pair : pager.storage.wals[pager.storage.active].wal_index) {
                    U64 db_start = page_size * pair.first;
                    co_await aio::file_write(ctx, pager.storage.db, Rng1U64{.start = db_start, .end = db_start + page_size}, writes[pair.first - 1].data);
                }
                os::file_resize_zero(pager.storage.db, pager.writer.extent * page_size);
                co_await aio::file_sync(ctx, pager.storage.db);
                co_await wal::reset(pager.storage.wals[pager.storage.active], ctx, pager.storage.wals[pager.storage.active].header.generation + 1, 0);
                clear(pager.storage.wals[pager.storage.active].wal_index);
            };

            BENCHMARK_ADVANCED("serial one-write-at-a-time checkpoint")(Catch::Benchmark::Chronometer meter) {
                meter.measure([&](int) {
                    reload_wal_index();
                    run_test_task(checkpoint_serial());
                });
            };
            BENCHMARK_ADVANCED("pager::checkpoint (concurrent)")(Catch::Benchmark::Chronometer meter) {
                meter.measure([&](int) {
                    reload_wal_index();
                    run_test_task(pager::checkpoint(pager));
                });
            };

            run_test_task(close_test_pager(pager));
        }
    }
}

// ============================================================================
// checkpoint concurrency
// ============================================================================

PAGER_TEST_CASE("checkpoint writes correct per-page content when completions arrive out of order", "[plexdb.pager.transaction]") {
    SimStorage storage;
    os::Handle db    = sim_file(storage.disk, "db");
    os::Handle wal_f = sim_file(storage.disk, "wal");

    U64           page_size = 64;
    Pager         pager;
    pager::Config config = TEST_PAGER_CONFIG;
    config.page_size     = page_size;
    co_await create_test_pager(pager, {.db = db, .wal = {wal_f}, .config = config}, storage.ctx);
    // pages 4..6 valid; bypasses new_page's bitmap bookkeeping
    pager.writer.extent      = 7;
    pager::Extent stored     = {.page_count = 7, .checksum = XXHash64::hash(&pager.writer.extent, sizeof(U64), 0)};
    U8            extent[64] = {};
    os::memory_copy(extent, &stored, sizeof(stored));

    U8 page1[64];
    U8 page2[64];
    U8 page3[64];
    os::memory_set(page1, 0x11, page_size);
    os::memory_set(page2, 0x22, page_size);
    os::memory_set(page3, 0x33, page_size);

    wal::PageWrite writes[4] = {
        {                 .page_idx = 4,  .data = page1},
        {                 .page_idx = 5,  .data = page2},
        {                 .page_idx = 6,  .data = page3},
        {.page_idx = pager::EXTENT_PAGE, .data = extent},
    };
    co_await wal::commit(pager.storage.wals[pager.storage.active], storage.ctx, TArrayView<const wal::PageWrite>{writes, 4}, 0);
    // @note pager.versions.pages stays empty, so every entry is uncached and
    // checkpoint must read them back from the WAL under concurrency.

    storage.io.holds = [](const SimOp&) {
        return true;
    };
    coroutine::JobSet checkpoint_job;
    coroutine::start(checkpoint_job, pager::checkpoint(pager));
    co_await settle();

    while (coroutine::running(checkpoint_job)) {
        REQUIRE(storage.io.parked.length > 0);
        // @note from the middle, so reads and writes of different pages interleave
        sim_finish(storage.io, storage.io.parked.length / 2);
        co_await settle();
    }
    sim_release(storage.io);

    for (U64 i = 0; i < 3; i++) {
        const U8* stored_page = storage.disk.files[file_of(db)].current.ptr + page_size * writes[i].page_idx;
        REQUIRE(os::memory_compare(stored_page, writes[i].data, page_size) == 0);
    }

    co_await close_test_pager(pager);
    co_return;
}

// ============================================================================
// two WAL segments: background checkpoint
// ============================================================================

namespace {
    constexpr U64 SEGMENT_TEST_PAGE_SIZE = 128;

    coroutine::Task<> require_page(Pager& p, U64 idx, U8 expected) {
        pager::ReadTx tx = co_await pager::begin_read(p);
        const U8*     r  = co_await rpage(tx.handle, idx);
        for (U64 i = 0; i < SEGMENT_TEST_PAGE_SIZE; i++) {
            REQUIRE(r[i] == expected);
        }
        pager::end(tx);
    }

    void require_db_page(const SimDisk& disk, os::Handle db, U64 idx, U8 expected) {
        for (U64 i = 0; i < SEGMENT_TEST_PAGE_SIZE; i++) {
            REQUIRE(disk.files[file_of(db)].current[idx * SEGMENT_TEST_PAGE_SIZE + i] == expected);
        }
    }
}

PAGER_TEST_CASE("background checkpoint lets commits become durable while it writes the db file", "[plexdb.pager.wal]") {
    SimStorage storage;
    os::Handle db = sim_file(storage.disk, "db");
    os::Handle w1 = sim_file(storage.disk, "wal0");
    os::Handle w2 = sim_file(storage.disk, "wal1");

    pager::Config config{
        .page_size                       = SEGMENT_TEST_PAGE_SIZE,
        .checkpoint_interval             = 1,
        .checkpoint_max_writes_in_flight = 2,
        .checkpoint_max_write_bytes      = 2 * SEGMENT_TEST_PAGE_SIZE,
    };
    Pager p;
    co_await create_test_pager(p, {
                                      .db = db, .wal = {w1, w2},
                                           .config = config
    },
                               storage.ctx);
    storage.io.history = {};
    storage.io.holds   = sim_ops(SimOpKind::Write, db);

    // the extent (1), bitset (3) and pages 4 .. 11, all adjacent
    constexpr U64 PAGE_COUNT = 8;
    U64           pages[PAGE_COUNT];
    {
        pager::WriteTx tx = co_await pager::begin_write(p);
        for (U64 i = 0; i < PAGE_COUNT; i++) {
            pages[i] = co_await new_page(tx.handle);
            os::memory_set(co_await rwpage(tx.handle, pages[i]), U8(0x10 + i), SEGMENT_TEST_PAGE_SIZE);
        }
        co_await pager::commit(move(tx));
    }
    co_await settle();
    REQUIRE(pages[0] == pager::FIRST_BITSET_PAGE + 1);
    REQUIRE(pages[PAGE_COUNT - 1] == pager::FIRST_BITSET_PAGE + PAGE_COUNT);
    REQUIRE(p.checkpoint.in_progress);
    REQUIRE(p.storage.active == 1);
    REQUIRE(count_in_flight(storage.io, sim_ops(SimOpKind::Write, db)) == 2);

    // commits while the checkpoint is held in the middle of its db writes
    {
        pager::WriteTx tx = co_await pager::begin_write(p);
        os::memory_set(co_await rwpage(tx.handle, pages[0]), 0xEE, SEGMENT_TEST_PAGE_SIZE);
        co_await pager::commit(move(tx));
    }
    // reuses page buffers freed by the commit above, which must not include the checkpoint's
    {
        pager::WriteTx tx = co_await pager::begin_write(p);
        os::memory_set(co_await rwpage(tx.handle, pages[PAGE_COUNT - 1]), 0xDD, SEGMENT_TEST_PAGE_SIZE);
        co_await pager::commit(move(tx));
    }
    REQUIRE(p.checkpoint.in_progress);
    REQUIRE(p.marks.durable == 3);
    REQUIRE(p.storage.wals[1].frame_count > 0);
    co_await require_page(p, pages[0], 0xEE);

    SECTION("a crash mid-checkpoint recovers the newest commit from the active segment") {
        SimStorage left;
        left.disk = after_failure(storage.disk, nullptr, {.kind = SimFailureKind::ProcessEnd});
        Pager recovered;
        co_await open_test_pager(recovered, {
                                                .db = db, .wal = {w1, w2},
                                                     .config = config
        },
                                 left.ctx);
        co_await require_page(recovered, pages[0], 0xEE);
        for (U64 i = 1; i + 1 < PAGE_COUNT; i++) {
            co_await require_page(recovered, pages[i], U8(0x10 + i));
        }
        co_await require_page(recovered, pages[PAGE_COUNT - 1], 0xDD);
        for (const auto& wal : recovered.storage.wals) {
            REQUIRE(wal.frame_count == 0);
        }
        co_await close_test_pager(recovered);
    }

    sim_release(storage.io);
    co_await settle();
    REQUIRE(!p.checkpoint.in_progress);
    REQUIRE(p.storage.wals[0].frame_count == 0);
    // header, then pages 1..9 in runs of two
    REQUIRE(count_issued(storage.io, sim_ops(SimOpKind::Write, db)) == 1 + 5);

    // the db file holds the sealed segment's snapshot, not the newer commit
    require_db_page(storage.disk, db, pages[0], 0x10);
    for (U64 i = 1; i < PAGE_COUNT; i++) {
        require_db_page(storage.disk, db, pages[i], U8(0x10 + i));
    }

    co_await close_test_pager(p);

    Pager reopened;

    co_await open_test_pager(reopened, {
                                           .db = db, .wal = {w1, w2},
                                                .config = config
    },
                             storage.ctx);
    co_await require_page(reopened, pages[0], 0xEE);
    co_await require_page(reopened, pages[PAGE_COUNT - 1], 0xDD);
    co_await close_test_pager(reopened);
}

PAGER_TEST_CASE("transactions that need a page while it is read from disk wait for that read", "[plexdb.pager.cache]") {
    SimStorage storage;
    os::Handle db = sim_file(storage.disk, "db");
    os::Handle w1 = sim_file(storage.disk, "wal0");
    os::Handle w2 = sim_file(storage.disk, "wal1");
    Pager      p;
    co_await create_test_pager(
        p, {
               .db = db, .wal = {w1, w2},
                    .config = {.page_size = CACHE_TEST_PAGE_SIZE, .checkpoint_interval = 1, .page_cache_pages = 1}
    },
        storage.ctx
    );
    U64 page = co_await cache_test_write(p, 0, 0x01);
    co_await settle();
    co_await cache_test_write(p, 0, 0x00); // evicts it
    co_await settle();

    storage.io.holds = sim_ops(SimOpKind::Read, db);
    Started<U8> reader;
    start_into(reader, gc_read(&p, page, Via::ReadTx));
    co_await settle();
    REQUIRE(storage.io.parked.length == 1);
    storage.io.holds = {};

    Started<U8> other;
    start_into(other, gc_read(&p, page, Via::ReadTx));
    Started<U64> writer;
    start_into(writer, cache_test_write(p, page, 0x02));
    co_await settle();
    CHECK(storage.io.parked.length == 1);
    CHECK(!finished(other.job));
    CHECK(!finished(writer.job));

    sim_release(storage.io);
    co_await settle();
    REQUIRE(finished(reader.job));
    REQUIRE(finished(other.job));
    REQUIRE(finished(writer.job));
    CHECK(reader.value == 0x01);
    CHECK(other.value == 0x01);
    CHECK(co_await gc_read(&p, page, Via::ReadTx) == 0x02);
    co_await close_test_pager(p);
}

PAGER_TEST_CASE("two WAL segments alternate across checkpoints and recover the latest commits", "[plexdb.pager.wal]") {
    os::File db{os::file_tmp()};
    os::File w1{os::file_tmp()};
    os::File w2{os::file_tmp()};

    pager::Config config{.page_size = SEGMENT_TEST_PAGE_SIZE, .checkpoint_interval = 3};
    Pager         p;
    co_await create_test_pager(p, {
                                      .db = db, .wal = {w1, w2},
                                           .config = config
    });
    U64 page;
    {
        pager::WriteTx tx = co_await pager::begin_write(p);
        page              = co_await new_page(tx.handle);
        co_await pager::commit(move(tx));
    }
    U64 checkpoints = 0;
    U32 last_active = p.storage.active;
    for (U8 value = 1; value <= 19; value++) {
        pager::WriteTx tx = co_await pager::begin_write(p);
        os::memory_set(co_await rwpage(tx.handle, page), value, SEGMENT_TEST_PAGE_SIZE);
        co_await pager::commit(move(tx));
        checkpoints += U64(p.storage.active != last_active);
        last_active = p.storage.active;
    }
    REQUIRE(checkpoints == 6);
    REQUIRE(!p.checkpoint.in_progress);
    REQUIRE(p.storage.wals[p.storage.active].frame_count > 0);
    REQUIRE(p.storage.wals[p.storage.active].header.generation < p.storage.wals[1 - p.storage.active].header.generation);
    co_await close_test_pager(p);

    Pager reopened;

    co_await open_test_pager(reopened, {
                                           .db = db, .wal = {w1, w2},
                                                .config = config
    });
    co_await require_page(reopened, page, 19);
    co_await close_test_pager(reopened);
}

PAGER_TEST_CASE("during a background checkpoint the active WAL doubles, the cache stays bounded, and checkpoint() waits its turn", "[plexdb.pager.wal]") {
    SimStorage storage;
    os::Handle db = sim_file(storage.disk, "db");
    os::Handle w1 = sim_file(storage.disk, "wal0");
    os::Handle w2 = sim_file(storage.disk, "wal1");

    constexpr U64 CACHE_PAGES = 16;
    pager::Config config{
        .page_size           = SEGMENT_TEST_PAGE_SIZE,
        .checkpoint_interval = 1,
        .page_cache_pages    = CACHE_PAGES,
        .wal_initial_bytes   = 8 * SEGMENT_TEST_PAGE_SIZE,
    };
    Pager p;
    co_await create_test_pager(p, {
                                      .db = db, .wal = {w1, w2},
                                           .config = config
    },
                               storage.ctx);
    storage.io.history = {};
    storage.io.holds   = sim_ops(SimOpKind::Write, db);

    U64 first;
    {
        pager::WriteTx tx = co_await pager::begin_write(p);
        first             = co_await new_page(tx.handle);
        os::memory_set(co_await rwpage(tx.handle, first), 0x01, SEGMENT_TEST_PAGE_SIZE);
        co_await pager::commit(move(tx));
    }
    REQUIRE(p.checkpoint.in_progress);
    U32 sealed = p.checkpoint.segment;
    U32 active = p.storage.active;
    REQUIRE(sealed != active);

    // every commit is past the interval, so each would checkpoint: they are deferred instead
    constexpr U64 COMMITS        = 30;
    constexpr U64 PAGES_PER_TX   = 4;
    U64           pages[COMMITS] = {};
    for (U64 c = 0; c < COMMITS; c++) {
        pager::WriteTx tx = co_await pager::begin_write(p);
        for (U64 i = 0; i < PAGES_PER_TX; i++) {
            U64 page = co_await new_page(tx.handle);
            os::memory_set(co_await rwpage(tx.handle, page), U8(0x40 + c), SEGMENT_TEST_PAGE_SIZE);
            pages[c] = i == 0 ? page : pages[c];
        }
        co_await pager::commit(move(tx));
        REQUIRE(p.checkpoint.in_progress);
        REQUIRE(p.storage.active == active);
    }
    REQUIRE(p.marks.durable == 1 + COMMITS);
    // 30 records of 1 header and 4 data blocks (plus the header frame) cannot fit in 8 blocks
    U64 active_bytes = os::file_get_stats(p.storage.wals[active].file).byte_count;
    REQUIRE(active_bytes >= 128 * SEGMENT_TEST_PAGE_SIZE);
    REQUIRE(active_bytes == p.storage.wals[active].capacity_blocks * SEGMENT_TEST_PAGE_SIZE);
    // eviction keeps running; only the sealed segment's pages are held for the checkpoint
    REQUIRE(length(p.versions.pages) <= CACHE_PAGES + length(p.storage.wals[sealed].wal_index) + PAGES_PER_TX);
    co_await require_page(p, first, 0x01);

    coroutine::JobSet explicit_checkpoint;
    coroutine::start(explicit_checkpoint, pager::checkpoint(p));
    co_await settle();
    REQUIRE(coroutine::running(explicit_checkpoint));

    sim_release(storage.io);
    co_await settle();
    REQUIRE(!coroutine::running(explicit_checkpoint));
    REQUIRE(!p.checkpoint.in_progress);
    REQUIRE(p.marks.checkpointed == p.marks.durable);
    for (const auto& wal : p.storage.wals) {
        REQUIRE(length(wal.wal_index) == 0);
    }
    for (U64 c = 0; c < COMMITS; c++) {
        require_db_page(storage.disk, db, pages[c], U8(0x40 + c));
    }

    co_await close_test_pager(p);

    Pager reopened;

    co_await open_test_pager(reopened, {
                                           .db = db, .wal = {w1, w2},
                                                .config = config
    },
                             storage.ctx);
    co_await require_page(reopened, first, 0x01);
    co_await require_page(reopened, pages[COMMITS - 1], U8(0x40 + COMMITS - 1));
    co_await close_test_pager(reopened);
}

PAGER_TEST_CASE("two WAL files recover in generation order", "[plexdb.pager.wal]") {
    SimStorage storage;
    os::Handle db = sim_file(storage.disk, "db");
    os::Handle w1 = sim_file(storage.disk, "wal0");
    os::Handle w2 = sim_file(storage.disk, "wal1");

    pager::Config config{.page_size = SEGMENT_TEST_PAGE_SIZE, .checkpoint_interval = MAX_U64, .wal_initial_bytes = 8 * SEGMENT_TEST_PAGE_SIZE};
    U64           page;
    Pager         p;
    co_await create_test_pager(p, {
                                      .db = db, .wal = {w1, w2},
                                           .config = config
    },
                               storage.ctx);
    {
        pager::WriteTx tx = co_await pager::begin_write(p);
        page              = co_await new_page(tx.handle);
        co_await pager::commit(move(tx));
    }

    {
        pager::WriteTx tx = co_await pager::begin_write(p);
        os::memory_set(co_await rwpage(tx.handle, page), 0x32, SEGMENT_TEST_PAGE_SIZE);
        co_await pager::commit(move(tx));
    }
    // seal the active file by hand, then commit into the other: both hold the page
    U32 older        = p.storage.active;
    p.storage.active = 1 - older;
    {
        pager::WriteTx tx = co_await pager::begin_write(p);
        os::memory_set(co_await rwpage(tx.handle, page), 0x33, SEGMENT_TEST_PAGE_SIZE);
        co_await pager::commit(move(tx));
    }
    REQUIRE(find(p.storage.wals[older].wal_index, page) != nullptr);
    REQUIRE(find(p.storage.wals[1 - older].wal_index, page) != nullptr);

    SimStorage left;
    left.disk = after_failure(storage.disk, nullptr, {.kind = SimFailureKind::ProcessEnd});
    Pager recovered;
    co_await open_test_pager(recovered, {
                                            .db = db, .wal = {w1, w2},
                                                 .config = config
    },
                             left.ctx);
    co_await require_page(recovered, page, 0x33);

    {
        U32 wal_idx      = recovered.storage.active;
        U32 next_wal_idx = (recovered.storage.active + 1) % recovered.storage.wals.cap;
        REQUIRE(recovered.storage.wals[wal_idx].header.generation < recovered.storage.wals[next_wal_idx].header.generation);
    }
    co_await close_test_pager(recovered);

    p.storage.active = older;
    co_await close_test_pager(p);
}
