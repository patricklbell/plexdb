#include <catch2/catch_test_macros.hpp>

#include <plexdb/test_macros/test_macros.h>

#include <coroutine>

import plexdb.base;
import plexdb.aio;
import plexdb.coroutine;
import plexdb.os;
import plexdb.pager;
import plexdb.pager.types;
import plexdb.test.pager_helpers;
import plexdb.test.sim_io;

using namespace plexdb;

// Model crash test: random concurrent write transactions run on a simulated disk that crashes at a
// random write or sync, and the database recovered from what the disk kept must be the state after
// some prefix of the commit order (G3) that includes every acknowledged commit (G2) and nothing
// from a rolled-back transaction (G4).
namespace {
    constexpr U64 CRASH_PAGE_SIZE = 1024; // two sectors, so a page can tear
    constexpr U64 CRASH_PAGES     = 6;
    constexpr U64 CRASH_TXS       = 24;

    struct Workload {
        Pager*                          pager = nullptr;
        SimDisk*                        disk  = nullptr;
        SimRng                          rng;
        DynamicArray<U64>               pages;     // page index of each modelled page
        DynamicArray<DynamicArray<U64>> writes;    // per transaction: the modelled pages it wrote
        DynamicArray<U64>               order;     // committed transactions, in commit order
        DynamicArray<U64>               acked_ops; // per transaction: disk ops when commit returned
    };

    // writes `id + 1` over one to three pages, then commits, aborts or drops the transaction
    coroutine::Task<> crash_tx(Workload* w, U64 id) {
        pager::WriteTx tx = co_await pager::begin_write(*w->pager);
        U64            n  = 1 + below(w->rng, 3);
        for (U64 k = 0; k < n; k++) {
            U64 pi = below(w->rng, CRASH_PAGES);
            os::memory_set(co_await pager::rwpage(tx.handle, w->pages[pi]), U8(id + 1), CRASH_PAGE_SIZE);
            push_back(w->writes[id], pi);
        }
        switch (below(w->rng, 6)) {
            case 0:
                co_await pager::abort(move(tx));
                co_return;
            case 1:
                co_return;
            default:
                break;
        }
        push_back(w->order, id);
        co_await pager::commit(move(tx));
        w->acked_ops[id] = w->disk->ops;
        pager::validate(*w->pager);
    }

    constexpr pager::Config CRASH_CONFIG{
        .page_size           = CRASH_PAGE_SIZE,
        .checkpoint_interval = 5,
        .wal_initial_bytes   = TEST_WAL_SIZING.initial_bytes,
    };

    // the disk's files: the db file, then the WAL files
    pager::PagerOptions crash_options(bool two_segments) {
        pager::PagerOptions options{.db = {.u64 = {0}}, .wal = {os::Handle{.u64 = {1}}}, .config = CRASH_CONFIG};
        if (two_segments) {
            push_back(options.wal, os::Handle{.u64 = {2}});
        }
        return options;
    }

    // runs the workload on `disk`, capturing a crash image just before op `crash_at`
    coroutine::Task<> run_crash_workload(SimDisk& disk, Workload& w, bool two_segments, bool concurrent, U64& base_ops) {
        sim_file(disk);
        sim_file(disk);
        sim_file(disk);
        aio::FileIOContext ctx = sim_io_context(&disk);

        Pager p;
        REQUIRE(co_await pager::open(p, ctx, crash_options(two_segments)));
        w.pager = &p;
        w.disk  = &disk;
        {
            pager::WriteTx tx = co_await pager::begin_write(p);
            for (U64 i = 0; i < CRASH_PAGES; i++) {
                U64 page = co_await pager::new_page(tx.handle);
                os::memory_zero(co_await pager::rwpage(tx.handle, page), CRASH_PAGE_SIZE);
                push_back(w.pages, page);
            }
            co_await pager::commit(move(tx));
        }
        base_ops = disk.ops;

        resize(w.writes, CRASH_TXS);
        resize(w.acked_ops, CRASH_TXS);
        for (U64& a : w.acked_ops) {
            a = MAX_U64;
        }
        coroutine::JobSet set;
        for (U64 id = 0; id < CRASH_TXS; id++) {
            if (concurrent) {
                coroutine::spawn(set, crash_tx(&w, id));
            } else {
                co_await crash_tx(&w, id);
            }
        }
        co_await coroutine::join_all(set);
        pager::validate(p);
        co_await pager::close(p);
        finish(disk);
    }

    // the first byte of every modelled page, after recovering from the crash image
    coroutine::Task<DynamicArray<U8>> recover(SimDisk& disk, const Workload& w, bool two_segments) {
        SimDisk            restarted = sim_restart(disk);
        aio::FileIOContext ctx       = sim_io_context(&restarted);
        Pager              p;
        REQUIRE(!co_await pager::open(p, ctx, crash_options(two_segments)));
        pager::validate(p);
        DynamicArray<U8> state;
        {
            pager::ReadTx tx = co_await pager::begin_read(p);
            for (U64 page : w.pages) {
                const U8* r = co_await pager::rpage(tx.handle, page);
                for (U64 i = 0; i < CRASH_PAGE_SIZE; i++) {
                    REQUIRE(r[i] == r[0]);
                }
                push_back(state, r[0]);
            }
        }
        co_await pager::close(p);
        co_return state;
    }

    coroutine::Task<> check_crash(U64 seed, bool two_segments, bool concurrent) {
        U64 base_ops  = 0;
        U64 total_ops = 0;
        {
            SimDisk  dry;
            Workload w;
            w.rng = SimRng{.state = seed};
            co_await run_crash_workload(dry, w, two_segments, concurrent, base_ops);
            total_ops = dry.ops;
        }

        // the setup commit always completes: crash points are drawn from the workload's ops
        SimRng  pick{.state = seed * 0x2545F4914F6CDD1D + 1};
        U64     crash_at = base_ops + below(pick, total_ops - base_ops + 1);
        SimDisk crashed;
        crashed.crash_at = crash_at;
        crashed.rng      = SimRng{.state = next(pick)};
        Workload cw;
        cw.rng = SimRng{.state = seed};
        co_await run_crash_workload(crashed, cw, two_segments, concurrent, base_ops);
        INFO("seed " << seed << (concurrent ? ", concurrent" : ", sequential") << (two_segments ? ", two WAL segments" : ", one WAL segment") << ", crash before op " << crash_at << " of " << total_ops);

        DynamicArray<U8> recovered = co_await recover(crashed, cw, two_segments);

        U64 must_include = 0; // commits that were acknowledged before the crash
        for (U64 n = 0; n < cw.order.length; n++) {
            if (cw.acked_ops[cw.order[n]] <= crash_at) {
                must_include = n + 1;
            }
        }
        DynamicArray<U8> model;
        resize(model, CRASH_PAGES);
        os::memory_zero(model.ptr, CRASH_PAGES);
        U64 matched = MAX_U64;
        for (U64 n = 0;; n++) {
            if (os::memory_compare(model.ptr, recovered.ptr, CRASH_PAGES) == 0) {
                matched = n;
            }
            if (n == cw.order.length) {
                break;
            }
            U64 id = cw.order[n];
            for (U64 pi : cw.writes[id]) {
                model[pi] = U8(id + 1);
            }
        }
        REQUIRE(matched != MAX_U64);
        REQUIRE(matched >= must_include);
    }
}

PAGER_TEST_CASE("crash at any write or sync recovers a prefix of the commit order holding every acknowledged commit", "[plexdb.pager.crash]") {
    for (bool two_segments : {false, true}) {
        for (bool concurrent : {false, true}) {
            for (U64 seed = 1; seed <= 60; seed++) {
                co_await check_crash(seed, two_segments, concurrent);
            }
        }
    }
}

// ============================================================================
// creation
// ============================================================================
namespace {
    struct AssertFailed {
        const char* message;
    };

    // asserts throw AssertFailed instead of failing the test
    struct ThrowingAsserts {
        AssertHandler previous = g_assert_handler;

        ThrowingAsserts() {
            set_assert_handler([](const char* message, const char*, const char*, unsigned) {
                throw AssertFailed{message};
            });
        }
        ThrowingAsserts(const ThrowingAsserts&)            = delete;
        ThrowingAsserts& operator=(const ThrowingAsserts&) = delete;
        ~ThrowingAsserts() {
            set_assert_handler(previous);
        }
    };

    // opens the disk's database and closes it again; false when the process stopped first
    coroutine::Task<bool> open_until_stopped(SimDisk& disk) {
        aio::FileIOContext ctx = sim_io_context(&disk);
        Pager              p;
        try {
            co_await pager::open(p, ctx, crash_options(true));
        } catch (const SimStopped&) {
            p.storage.io = nullptr;
            co_return false;
        }
        co_await pager::close(p);
        co_return true;
    }

    // why opening the disk's database is refused, or empty when it opens
    coroutine::Task<AutoString8> refusal(SimDisk& disk) {
        ThrowingAsserts    throwing;
        aio::FileIOContext ctx = sim_io_context(&disk);
        Pager              p;
        try {
            co_await pager::open(p, ctx, crash_options(true));
        } catch (const AssertFailed& failed) {
            p.storage.io = nullptr;
            co_return AutoString8(failed.message);
        }
        co_await pager::close(p);
        co_return AutoString8{};
    }

    void add_files(SimDisk& disk) {
        for (U64 i = 0; i < 3; i++) {
            sim_file(disk);
        }
    }

    // a whole database holding one page filled with `fill`
    coroutine::Task<U64> create_with_page(SimDisk& disk, U8 fill) {
        add_files(disk);
        aio::FileIOContext ctx = sim_io_context(&disk);
        Pager              p;
        REQUIRE(co_await pager::open(p, ctx, crash_options(true)));
        U64 page;
        {
            pager::WriteTx tx = co_await pager::begin_write(p);
            page              = co_await pager::new_page(tx.handle);
            os::memory_set(co_await pager::rwpage(tx.handle, page), fill, CRASH_PAGE_SIZE);
            co_await pager::commit(move(tx));
        }
        co_await pager::close(p);
        co_return page;
    }
}

PAGER_TEST_CASE("a database whose creation was interrupted any number of times still opens", "[plexdb.pager.crash]") {
    for (U64 seed = 1; seed <= 1000; seed++) {
        SimRng  rng{.state = seed * 0x9E3779B97F4A7C15};
        SimDisk disk;
        disk.rng = SimRng{.state = next(rng)};
        add_files(disk);
        INFO("seed " << seed);
        for (U64 attempt = 0; attempt < 6; attempt++) {
            bool power_loss = below(rng, 2) == 0;
            U64  end        = disk.ops + below(rng, 40);
            disk.stop_at    = end;
            disk.crash_at   = power_loss ? end : MAX_U64;
            co_await open_until_stopped(disk);
            if (power_loss) {
                finish(disk);
                disk     = sim_restart(disk);
                disk.rng = SimRng{.state = next(rng)};
            }
        }
        disk.stop_at  = MAX_U64;
        disk.crash_at = MAX_U64;

        aio::FileIOContext ctx = sim_io_context(&disk);
        U64                page;
        {
            Pager p;
            co_await pager::open(p, ctx, crash_options(true));
            pager::WriteTx tx = co_await pager::begin_write(p);
            page              = co_await pager::new_page(tx.handle);
            os::memory_set(co_await pager::rwpage(tx.handle, page), 0x7E, CRASH_PAGE_SIZE);
            co_await pager::commit(move(tx));
            co_await pager::close(p);
        }
        finish(disk);
        SimDisk            restarted     = sim_restart(disk);
        aio::FileIOContext restarted_ctx = sim_io_context(&restarted);
        Pager              p;
        REQUIRE(!co_await pager::open(p, restarted_ctx, crash_options(true)));
        {
            pager::ReadTx tx = co_await pager::begin_read(p);
            REQUIRE((co_await pager::rpage(tx.handle, page))[0] == 0x7E);
        }
        co_await pager::close(p);
    }
}

PAGER_TEST_CASE("files that may hold data are refused, never replaced", "[plexdb.pager.crash]") {
    SimDisk disk;
    co_await create_with_page(disk, 0x11);
    DynamicArray<U8>& db  = disk.files[0].current;
    DynamicArray<U8>& wal = disk.files[1].current;
    AutoString8       reason;

    SECTION("a damaged header") {
        db[sizeof(pager::HEADER_MAGIC) + 4] ^= 0xFF;
        reason = "database header is damaged";
    }
    SECTION("a zeroed header") {
        os::memory_zero(db.ptr, CRASH_PAGE_SIZE);
        reason = "not a plexdb database file";
    }
    SECTION("another program's file") {
        os::memory_set(db.ptr, 'x', db.length);
        resize(db, 100_u64);
        resize(wal, 0_u64);
        resize(disk.files[2].current, 0_u64);
        reason = "not a plexdb database file";
    }
    SECTION("a missing WAL file") {
        resize(wal, 0_u64);
        reason = "a WAL file of this database is missing or empty: it may have held committed transactions";
    }
    SECTION("another database's WAL file") {
        SimDisk other;
        co_await create_with_page(other, 0x22);
        wal    = other.files[1].current;
        reason = "WAL file belongs to another database";
    }
    SECTION("a damaged extent") {
        {
            aio::FileIOContext ctx = sim_io_context(&disk);
            Pager              p;
            co_await pager::open(p, ctx, crash_options(true));
            co_await pager::close(p);
        }
        db[pager::EXTENT_PAGE * CRASH_PAGE_SIZE] -= 1;
        reason = "database extent is damaged";
    }
    U64 byte_count = db.length;
    CHECK(co_await refusal(disk) == reason);
    CHECK(db.length == byte_count);
}
