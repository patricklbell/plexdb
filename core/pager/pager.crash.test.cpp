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
                co_await pager::abort(tx);
                co_return;
            case 1:
                co_return;
            default:
                break;
        }
        push_back(w->order, id);
        co_await pager::commit(tx);
        w->acked_ops[id] = w->disk->ops;
        pager::validate(*w->pager);
    }

    struct CrashFiles {
        os::File db{os::file_tmp()};
        os::File wal0{os::file_tmp()};
        os::File wal1{os::file_tmp()};
    };

    pager::WalFiles wal_files(const CrashFiles& f, bool two_segments) {
        return pager::WalFiles{f.wal0, two_segments ? os::Handle(f.wal1) : os::zero_handle()};
    }

    constexpr pager::Config CRASH_CONFIG{
        .checkpoint_interval = 5,
        .wal_initial_bytes   = TEST_WAL_SIZING.initial_bytes,
    };

    // runs the workload on `disk`, capturing a crash image just before op `crash_at`
    coroutine::Task<> run_crash_workload(SimDisk& disk, Workload& w, bool two_segments, bool concurrent, U64& base_ops) {
        CrashFiles files;
        track(disk, files.db);
        track(disk, files.wal0);
        track(disk, files.wal1);
        aio::FileIOContext ctx = sim_io_context(&disk);

        Pager         p;
        pager::Header header = co_await pager::create(ctx, files.db, CRASH_PAGE_SIZE);
        co_await pager::init(p, &ctx, files.db, wal_files(files, two_segments), header, CRASH_CONFIG);
        w.pager = &p;
        w.disk  = &disk;
        {
            pager::WriteTx tx = co_await pager::begin_write(p);
            for (U64 i = 0; i < CRASH_PAGES; i++) {
                U64 page = co_await pager::new_page(tx.handle);
                os::memory_zero(co_await pager::rwpage(tx.handle, page), CRASH_PAGE_SIZE);
                push_back(w.pages, page);
            }
            co_await pager::commit(tx);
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
        co_await pager::destroy(p);
        finish(disk);
    }

    // the first byte of every modelled page, after recovering from the crash image
    coroutine::Task<DynamicArray<U8>> recover(SimDisk& disk, const Workload& w, bool two_segments) {
        CrashFiles files{
            .db   = sim_write_image(disk.files[0].crashed),
            .wal0 = sim_write_image(disk.files[1].crashed),
            .wal1 = sim_write_image(disk.files[2].crashed),
        };
        Pager p;
        co_await test_pager(p, files.db, wal_files(files, two_segments), CRASH_CONFIG);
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
        co_await destroy_test_pager(p);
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
