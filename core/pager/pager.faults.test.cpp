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

// One run is recorded on a simulated disk, then replayed with every failure the disk can have at
// every op: power loss, the process ending, and the op itself failing. pager.crash.test.cpp draws
// its workloads and crashes at random instead.
namespace {
    constexpr U64 PAGE_SIZE = 1024; // two sectors, so a page can tear
    constexpr U64 PAGES     = 4;
    constexpr U64 TXS       = 14;

    pager::PagerOptions sim_options(bool two_wals) {
        pager::PagerOptions options{
            .db     = {.u64 = {0}},
            .wal    = {os::Handle{.u64 = {1}}},
            .config = {.page_size = PAGE_SIZE, .checkpoint_interval = 3, .wal_initial_bytes = 6 * PAGE_SIZE},
        };
        if (two_wals) {
            push_back(options.wal, os::Handle{.u64 = {2}});
        }
        return options;
    }

    void add_files(SimDisk& disk) {
        for (U64 i = 0; i < 3; i++) {
            sim_file(disk);
        }
    }

    struct Recording {
        SimDisk           disk;
        DynamicArray<U64> pages;
        U64               base_ops = 0;
        // one per commit, in commit order: the ops done when it returned, and every page's fill then
        DynamicArray<U64>              acked_ops;
        DynamicArray<Array<U8, PAGES>> states;
    };

    // writes the next one to three pages, then commits, or aborts every fifth time
    coroutine::Task<> run_tx(Recording* r, Pager* p, U64 id) {
        pager::WriteTx   tx    = co_await pager::begin_write(*p);
        Array<U8, PAGES> state = r->states[r->states.length - 1];
        for (U64 k = 0; k < 1 + id % 3; k++) {
            U64 page    = (id + k) % PAGES;
            state[page] = U8(id + 1);
            os::memory_set(co_await pager::rwpage(tx.handle, r->pages[page]), state[page], PAGE_SIZE);
        }
        if (id % 5 == 4) {
            co_await pager::abort(move(tx));
            co_return;
        }
        U64 n = r->states.length;
        push_back(r->states, state);
        push_back(r->acked_ops, MAX_U64);
        co_await pager::commit(move(tx));
        r->acked_ops[n] = r->disk.ops;
    }

    coroutine::Task<> record(Recording& r, bool two_wals, bool concurrent) {
        add_files(r.disk);
        r.disk.records         = true;
        aio::FileIOContext ctx = sim_io_context(&r.disk);
        Pager              p;
        REQUIRE(co_await pager::open(p, ctx, sim_options(two_wals)));
        {
            pager::WriteTx tx = co_await pager::begin_write(p);
            for (U64 i = 0; i < PAGES; i++) {
                push_back(r.pages, co_await pager::new_page(tx.handle));
                os::memory_zero(co_await pager::rwpage(tx.handle, r.pages[i]), PAGE_SIZE);
            }
            co_await pager::commit(move(tx));
        }
        r.base_ops = r.disk.ops;
        push_back(r.states, Array<U8, PAGES>{});
        push_back(r.acked_ops, r.base_ops);

        coroutine::JobSet txs;
        for (U64 id = 0; id < TXS; id++) {
            coroutine::spawn(txs, run_tx(&r, &p, id));
            if (!concurrent) {
                co_await coroutine::join_all(txs);
            }
        }
        co_await coroutine::join_all(txs);
        co_await pager::close(p);
    }

    // opens the disk's database and returns which commit's state it holds
    coroutine::Task<U64> recovered_state(SimDisk& disk, const Recording& r, bool two_wals) {
        aio::FileIOContext ctx = sim_io_context(&disk);
        Pager              p;
        REQUIRE(!co_await pager::open(p, ctx, sim_options(two_wals)));
        pager::validate(p);
        Array<U8, PAGES> state{};
        {
            pager::ReadTx tx = co_await pager::begin_read(p);
            for (U64 i = 0; i < PAGES; i++) {
                const U8* page = co_await pager::rpage(tx.handle, r.pages[i]);
                state[i]       = page[0];
                for (U64 b = 0; b < PAGE_SIZE; b++) {
                    if (page[b] != page[0]) {
                        FAIL("a page holds parts of two commits");
                    }
                }
            }
        }
        co_await pager::close(p);
        for (U64 n = r.states.length; n > 0; n--) {
            if (os::memory_compare(&r.states[n - 1], &state, sizeof(state)) == 0) {
                co_return n - 1;
            }
        }
        FAIL("recovered a state no commit left");
        co_return MAX_U64;
    }

    // The database must open with every commit acknowledged by `ops`, and once it has opened, keep
    // that state through a power loss at any op of the recovery or after it.
    // @note with one WAL, a commit whose sync failed can be left half applied by losing power during
    // the recovery: `through_recovery` is then false, and only the state after it is checked
    coroutine::Task<> check_recovery(SimDisk left, const Recording& r, U64 ops, bool two_wals, bool through_recovery) {
        U64 acked = 0;
        for (U64 n = 0; n < r.acked_ops.length; n++) {
            acked = r.acked_ops[n] <= ops ? n : acked;
        }
        SimDisk replayed = copy_files(left);
        left.records     = true;
        U64 opened       = co_await recovered_state(left, r, two_wals);
        REQUIRE(opened >= acked);

        for (U64 at = 0; at <= left.history.length; at++) {
            bool checked = through_recovery || at == left.history.length;
            for (U64 outcome = 0; checked && outcome < min(power_loss_count(replayed), 2_u64); outcome++) {
                INFO("then power lost before op " << at << " of the recovery, outcome " << outcome);
                SimDisk again = after_power_loss(replayed, outcome);
                U64     state = co_await recovered_state(again, r, two_wals);
                REQUIRE(state >= acked);
                REQUIRE((at < left.history.length || state == opened));
            }
            if (at < left.history.length) {
                apply_op(replayed, left.history[at]);
            }
        }
    }
}

PAGER_TEST_CASE("every failure at every op leaves every acknowledged commit", "[plexdb.pager.faults]") {
    for (bool two_wals : {false, true}) {
        for (bool concurrent : {false, true}) {
            Recording r;
            co_await record(r, two_wals, concurrent);
            SimDisk disk;
            add_files(disk);
            for (U64 at = 0; at < r.disk.history.length; at++) {
                const SimOp& op = r.disk.history[at];
                if (at >= r.base_ops) {
                    INFO((two_wals ? "two WALs" : "one WAL") << (concurrent ? ", concurrent" : ", sequential") << ", op " << at << " of " << r.disk.history.length);
                    for (U64 outcome = 0; outcome < power_loss_count(disk); outcome++) {
                        INFO("power lost before it, outcome " << outcome);
                        co_await check_recovery(after_power_loss(disk, outcome), r, at, two_wals, true);
                    }
                    {
                        INFO("the process ended before it");
                        co_await check_recovery(copy_files(disk), r, at, two_wals, true);
                    }
                    for (U64 outcome = 0; outcome < failed_op_count(disk, op); outcome++) {
                        INFO((op.is_sync ? "sync" : "write") << " failed, outcome " << outcome);
                        co_await check_recovery(after_failed_op(disk, op, outcome), r, at, two_wals, two_wals || !op.is_sync);
                    }
                }
                apply_op(disk, op);
            }
        }
    }
}

namespace {
    // The database must open, take a commit, and keep it through a power loss.
    coroutine::Task<> check_usable(SimDisk left) {
        U64 page = 0;
        {
            aio::FileIOContext ctx = sim_io_context(&left);
            Pager              p;
            co_await pager::open(p, ctx, sim_options(true));
            pager::WriteTx tx = co_await pager::begin_write(p);
            page              = co_await pager::new_page(tx.handle);
            os::memory_set(co_await pager::rwpage(tx.handle, page), 0x7E, PAGE_SIZE);
            co_await pager::commit(move(tx));
            co_await pager::close(p);
        }
        SimDisk            lost = after_power_loss(left, 0);
        aio::FileIOContext ctx  = sim_io_context(&lost);
        Pager              p;
        REQUIRE(!co_await pager::open(p, ctx, sim_options(true)));
        {
            pager::ReadTx tx = co_await pager::begin_read(p);
            REQUIRE((co_await pager::rpage(tx.handle, page))[0] == 0x7E);
        }
        co_await pager::close(p);
    }

    // opens and closes the database on `start`, then again on what every failure at every op of that
    // leaves, `depth` failures deep
    coroutine::Task<> interrupt_creation(SimDisk start, U64 depth) {
        SimDisk disk  = copy_files(start);
        start.records = true;
        {
            aio::FileIOContext ctx = sim_io_context(&start);
            Pager              p;
            co_await pager::open(p, ctx, sim_options(true));
            co_await pager::close(p);
        }
        for (const SimOp& op : start.history) {
            INFO("failure before op " << disk.ops << " of " << start.history.length << ", depth " << depth);
            for (U64 outcome = 0; outcome < power_loss_count(disk) + failed_op_count(disk, op); outcome++) {
                INFO("outcome " << outcome << (outcome < power_loss_count(disk) ? " of losing power" : " of the op failing"));
                auto left = [&] {
                    U64 losses = power_loss_count(disk);
                    return outcome < losses ? after_power_loss(disk, outcome) : after_failed_op(disk, op, outcome - losses);
                };
                co_await check_usable(left());
                if (depth > 1) {
                    co_await interrupt_creation(left(), depth - 1);
                }
            }
            apply_op(disk, op);
        }
    }
}

PAGER_TEST_CASE("a database opens after any two failures while it was created", "[plexdb.pager.faults]") {
    SimDisk disk;
    add_files(disk);
    co_await interrupt_creation(move(disk), 2);
}
