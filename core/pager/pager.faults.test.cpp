#include <catch2/catch_test_macros.hpp>

#include <plexdb/test_macros/test_macros.h>

#include <coroutine>

import plexdb.base;
import plexdb.aio;
import plexdb.coroutine;
import plexdb.os;
import plexdb.pager;
import plexdb.pager.types;
import plexdb.dynamic.containers;
import plexdb.test.pager_helpers;
import plexdb.test.random;
import plexdb.test.sim_disk;
import plexdb.test.sim_io;
import plexdb.test.throwing_asserts;

using namespace plexdb;

// a life is one process: open, transactions, close. It is recorded on a simulated disk, a failure
// is applied at a recorded event, and the next life checks what was promised
namespace {
    constexpr U64 PAGE_SIZE      = 1024; // two sectors, so pages can tear
    constexpr U64 SLOTS          = 4;
    constexpr U64 DIRECTORY_PAGE = pager::FIRST_BITSET_PAGE + 1;
    constexpr U64 LIFE_US        = 1'000'000'000;

    // expected contents: one page per slot, with one stamp in its first and last word and one in all
    // others, so a write of the first is two small changes. The directory page maps slots to pages
    struct Stamp {
        U64  edge                           = 0;
        U64  body                           = 0;
        bool operator==(const Stamp&) const = default;
    };
    using Stamps             = Array<Stamp, SLOTS>;
    constexpr U64 PAGE_WORDS = PAGE_SIZE / sizeof(U64);

    struct Workload {
        U64        seed              = 1;
        U64        writers           = 0;
        U64        txs_per_writer    = 0;
        U64        readers           = 0;
        bool       two_wals          = true;
        U64        checkpoint_every  = 3;
        U64        cache_pages       = 65536;
        U64        checkpoint_writes = 8;
        U64        wal_pages         = 6;
        U64        think_us          = 0;
        SimLatency latency           = {};
    };

    AutoString8 describe(const Workload& w) {
        return fmt(
            "%llu writers of %llu transactions, %llu readers, %d WALs of %llu pages, checkpoint every %llu with %llu writes, "
            "%llu cached pages, think %llu us, access %llu-%llu us, sync %llu-%llu us",
            w.writers, w.txs_per_writer, w.readers, w.two_wals ? 2 : 1, w.wal_pages, w.checkpoint_every, w.checkpoint_writes,
            w.cache_pages, w.think_us, w.latency.access.start, w.latency.access.end, w.latency.sync.start, w.latency.sync.end
        );
    }

    pager::PagerOptions options_of(const Workload& w) {
        pager::PagerOptions options{
            .db     = sim_handle(0),
            .wal    = {sim_handle(1)},
            .config = {
                       .page_size                       = PAGE_SIZE,
                       .checkpoint_interval             = w.checkpoint_every,
                       .page_cache_pages                = w.cache_pages,
                       .wal_initial_bytes               = w.wal_pages * PAGE_SIZE,
                       .checkpoint_max_writes_in_flight = w.checkpoint_writes,
                       .checkpoint_max_write_bytes      = 2 * PAGE_SIZE,
                       },
        };
        if (w.two_wals) {
            push_back(options.wal, sim_handle(2));
        }
        return options;
    }

    SimDisk empty_disk() {
        SimDisk disk;
        sim_file(disk, "db  ");
        sim_file(disk, "wal0");
        sim_file(disk, "wal1");
        return disk;
    }

    // ========================================================================
    // one life
    // ========================================================================
    // states a life may find, oldest first, and the oldest acknowledged
    struct Promise {
        DynamicArray<Stamps> states    = {Stamps{}};
        U64                  acked     = 0;
        S64                  timestamp = 0; // of that one
    };

    struct Commit {
        Stamps stamps;
        U64    acked_at  = MAX_U64; // event count when acknowledged
        S64    timestamp = 0;
    };

    struct Life {
        SimIo                io;
        DynamicArray<Commit> commits; // first is the state at open
        U64                  opened_at  = MAX_U64;
        U64                  last_stamp = 0;
        AutoString8          problem;
    };

    U64 newest_acked(const Life& life) {
        U64 n = life.commits.length - 1;
        while (life.commits[n].acked_at == MAX_U64) {
            n--;
        }
        return n;
    }

    coroutine::Task<> read_stamps(Life* life, pager::ReadHandle tx, U64 think_us, Stamps* out) {
        Array<U64, SLOTS> pages;
        os::memory_copy(&pages, co_await pager::rpage(tx, DIRECTORY_PAGE), sizeof(pages));
        for (U64 slot = 0; slot < SLOTS; slot++) {
            const U64* words = reinterpret_cast<const U64*>(co_await pager::rpage(tx, pages[slot]));
            (*out)[slot]     = Stamp{.edge = words[0], .body = words[1]};
            if (think_us > 0) {
                co_await sim_delay(&life->io, think_us);
            }
            for (U64 i = 0; i < PAGE_WORDS; i++) {
                bool is_edge = i == 0 || i == PAGE_WORDS - 1;
                assert_true_always(words[i] == (is_edge ? words[0] : words[1]), "a page holds parts of two writes, or changed while it was read");
            }
        }
    }

    // writes one to three slots, in whole or only their edges, sometimes to a new page; sometimes
    // rolls back
    coroutine::Task<> run_tx(Life* life, Pager* p, SimRng* rng) {
        pager::WriteTx    tx     = co_await pager::begin_write(*p);
        Stamps            stamps = life->commits[life->commits.length - 1].stamps;
        U64               stamp  = ++life->last_stamp;
        Array<U64, SLOTS> pages;
        os::memory_copy(&pages, co_await pager::rpage(tx.handle, DIRECTORY_PAGE), sizeof(pages));
        for (U64 left = 1 + below(*rng, 3); left > 0; left--) {
            U64  slot  = below(*rng, SLOTS);
            bool moves = one_in(*rng, 4);
            if (moves) {
                co_await pager::delete_page(tx.handle, pages[slot]);
                pages[slot] = co_await pager::new_page(tx.handle);
                os::memory_copy(co_await pager::rwpage(tx.handle, DIRECTORY_PAGE), &pages, sizeof(pages));
            }
            U64* words = reinterpret_cast<U64*>(co_await pager::rwpage(tx.handle, pages[slot]));
            assert_true_always(moves || (words[0] == stamps[slot].edge && words[1] == stamps[slot].body), "a writer does not see the newest commit");
            bool whole = moves || one_in(*rng, 2);
            for (U64 i = 1; whole && i < PAGE_WORDS - 1; i++) {
                words[i] = stamp;
            }
            words[0]              = stamp;
            words[PAGE_WORDS - 1] = stamp;
            stamps[slot]          = Stamp{.edge = stamp, .body = whole ? stamp : stamps[slot].body};
        }
        U64 end = below(*rng, 10);
        if (end == 0) {
            co_await pager::abort(move(tx));
        } else if (end > 1) {
            U64 n = life->commits.length;
            push_back(life->commits, Commit{.stamps = stamps, .timestamp = pager::next_timestamp(tx)});
            co_await pager::commit(move(tx));
            life->commits[n].acked_at = life->io.history.events.length;
        }
    }

    coroutine::Task<> run_writer(Life* life, Pager* p, Workload w, U64 id) {
        SimRng rng = rng_of(w.seed * 64 + id);
        for (U64 i = 0; i < w.txs_per_writer; i++) {
            co_await run_tx(life, p, &rng);
            // @note validate() does not count pages being loaded
            if (w.latency.access.end == 0) {
                pager::validate(*p);
            }
            if (w.think_us > 0) {
                co_await sim_delay(&life->io, below(rng, w.think_us + 1));
            }
        }
    }

    // reads the same snapshot twice while writers commit
    coroutine::Task<> run_reader(Life* life, Pager* p, Workload w) {
        for (U64 i = 0; i < w.txs_per_writer; i++) {
            U64           acked = newest_acked(*life);
            pager::ReadTx tx    = co_await pager::begin_read(*p);
            Stamps        first;
            Stamps        again;
            co_await read_stamps(life, tx.handle, w.think_us, &first);
            co_await read_stamps(life, tx.handle, w.think_us, &again);
            assert_true_always(first == again, "a snapshot changed while it was read");
            bool known = false;
            for (U64 n = acked; n < life->commits.length; n++) {
                known |= life->commits[n].stamps == first;
            }
            assert_true_always(known, "a reader sees a state no commit left, or misses an answered commit");
        }
    }

    coroutine::Task<> create_slots(Pager* p) {
        pager::WriteTx    tx        = co_await pager::begin_write(*p);
        U64               directory = co_await pager::new_page(tx.handle);
        Array<U64, SLOTS> pages;
        for (U64& page : pages) {
            page = co_await pager::new_page(tx.handle);
        }
        assert_true_always(directory == DIRECTORY_PAGE, "the directory is not the first page allocated");
        os::memory_copy(co_await pager::rwpage(tx.handle, DIRECTORY_PAGE), &pages, sizeof(pages));
        co_await pager::commit(move(tx));
    }

    coroutine::Task<> live(Life* life, Workload w, const Promise* promise) {
        aio::FileIOContext ctx = sim_io_context(&life->io);
        Pager              p;
        co_await pager::open(p, ctx, options_of(w));
        pager::validate(p);

        bool   has_slots = p.writer.extent > DIRECTORY_PAGE;
        Stamps found;
        if (has_slots) {
            pager::ReadTx tx = co_await pager::begin_read(p);
            co_await read_stamps(life, tx.handle, 0, &found);
        }
        bool known = false;
        for (U64 n = promise->acked; n < promise->states.length; n++) {
            known |= promise->states[n] == found;
        }
        assert_true_always(known, "recovery lost an answered commit, or left a state no commit did");
        assert_true_always(p.writer.timestamp >= promise->timestamp, "recovery forgot the timestamp of an answered commit");
        for (const Stamps& state : promise->states) {
            for (const Stamp& stamp : state) {
                life->last_stamp = max(life->last_stamp, stamp.edge);
            }
        }
        life->opened_at = life->io.history.events.length;
        push_back(life->commits, Commit{.stamps = found, .acked_at = life->opened_at, .timestamp = p.writer.timestamp});

        if (w.writers > 0) {
            if (!has_slots) {
                co_await create_slots(&p);
            }
            coroutine::JobSet clients;
            for (U64 i = 0; i < w.writers; i++) {
                coroutine::start(clients, run_writer(life, &p, w, i));
            }
            for (U64 i = 0; i < w.readers; i++) {
                coroutine::start(clients, run_reader(life, &p, w));
            }
            co_await coroutine::join(clients);
        }
        pager::validate(p);
        co_await pager::close(p);
    }

    // `depth` earlier lives set the clock
    void run_life(Life& life, SimDisk& disk, const Workload& w, const Promise& promise, U64 depth) {
        life.io.disk    = &disk;
        life.io.latency = w.latency;
        life.io.rng     = rng_of(~w.seed);
        life.io.entropy = rng_of(w.seed + depth);
        life.io.now_us  = S64((depth + 1) * LIFE_US);
        struct Stopped {};
        SimShims        shims{&life.io};
        ThrowingAsserts throwing;
        try {
            coroutine::run(live(&life, w, &promise), [&life]() {
                if (first_failed_assert() || !sim_step(life.io)) {
                    throw Stopped{};
                }
                return true;
            });
        } catch (const AssertFailed&) {
        } catch (const Stopped&) {
            if (!first_failed_assert()) {
                life.problem = "every coroutine waits for something that never happens"_as;
            }
        }
        if (first_failed_assert()) {
            life.problem = AutoString8(first_failed_assert());
        }
    }

    // promised state at event `at`
    Promise promise_at(const Life& life, const Promise& before, U64 at) {
        if (at < life.opened_at) {
            return before;
        }
        Promise promise{.states = {}, .acked = 0};
        for (U64 n = 0; n < life.commits.length; n++) {
            push_back(promise.states, life.commits[n].stamps);
            if (life.commits[n].acked_at <= at) {
                promise.acked     = n;
                promise.timestamp = life.commits[n].timestamp;
            }
        }
        return promise;
    }

    // ========================================================================
    // one failure
    // ========================================================================
    struct Ending {
        const Life& life;
        U64         at;     // applied before this event
        SimDisk     before; // disk at `at`
    };

    const SimOp* completing_at(const Life& life, U64 at) {
        if (at == life.io.history.events.length || !life.io.history.events[at].completes) {
            return nullptr;
        }
        return &life.io.history.ops[life.io.history.events[at].op];
    }

    // @note with one WAL, power loss during recovery can half apply a commit whose sync failed
    bool holds_through_recovery(const Workload& w, SimFailure failure) {
        return w.two_wals || failure.kind != SimFailureKind::FailedOp;
    }

    // whether the event changes what a failure leaves
    bool matters(const SimHistory& history, const SimEvent& event) {
        SimOpKind kind = history.ops[event.op].kind;
        return event.completes ? kind == SimOpKind::Sync || kind == SimOpKind::Write : kind == SimOpKind::Write || kind == SimOpKind::Resize;
    }

    // a life on `left`, then one after power loss at each of its events; returns the error, or empty
    AutoString8 check_recovery(const SimDisk& left, const Workload& w, const Promise& promise, U64 depth, bool through_recovery, DynamicTaggedSet<U64>& seen) {
        U64 key = hash_of(left) ^ hash(promise.acked * 2 + U64(through_recovery)) ^ hash(depth) ^ hash(~U64(promise.timestamp));
        if (!try_insert(seen, key)) {
            return {};
        }
        Workload recovery{.two_wals = w.two_wals, .wal_pages = w.wal_pages};
        SimDisk  disk = left;
        Life     life;
        run_life(life, disk, recovery, promise, depth);
        auto report = [&](const Life& failed, const char* when) {
            return fmt("%s, %s:\n%s", when, failed.problem.c_str, trace(disk, failed.io.history, failed.io.history.events.length).c_str);
        };
        if (life.problem.length > 0) {
            return report(life, "on the next start");
        }
        disk = left;
        for (U64 at = 0; at <= life.io.history.events.length; at++) {
            bool last = at == life.io.history.events.length;
            if (last || (through_recovery && matters(life.io.history, life.io.history.events[at]))) {
                for (U64 outcome = 0; outcome < (disk.unsynced.length > 0 ? 2 : 1); outcome++) {
                    SimDisk again   = after_failure(disk, nullptr, {.kind = SimFailureKind::PowerLoss, .outcome = outcome});
                    Promise still   = promise_at(life, promise, at);
                    U64     its_key = hash_of(again) ^ hash(still.acked * 2 + still.states.length) ^ hash(depth + 1000);
                    if (!try_insert(seen, its_key)) {
                        continue;
                    }
                    Life second;
                    run_life(second, again, recovery, still, depth + 1);
                    if (second.problem.length > 0) {
                        AutoString8 first = trace(disk, life.io.history, at);
                        return fmt("the next start lost power at its event %llu:\n%s%s", at, first.c_str, report(second, "on the start after that").c_str);
                    }
                }
            }
            if (!last) {
                replay(disk, life.io.history, life.io.history.events[at]);
            }
        }
        return {};
    }

    AutoString8 report(const Ending& e, const Workload& w, const char* failure, const AutoString8& problem) {
        AutoString8 ran    = describe(w);
        AutoString8 events = trace(e.before, e.life.io.history, e.at);
        return fmt("%s\n%s, before event %llu of %llu:\n%s", ran.c_str, failure, e.at, e.life.io.history.events.length, events.c_str) + problem;
    }

    // every failure at `at`; returns the error, or empty
    AutoString8 check_every_failure(const Ending& e, const Workload& w, const Promise& before, U64 depth, DynamicTaggedSet<U64>& seen) {
        const SimOp* completing = completing_at(e.life, e.at);
        Promise      promise    = promise_at(e.life, before, e.at);
        for (U64 n = 0; n < failure_count(e.before, completing); n++) {
            SimFailure  failure = nth_failure(e.before, completing, n);
            SimDisk     left    = after_failure(e.before, completing, failure);
            AutoString8 problem = check_recovery(left, w, promise, depth + 1, holds_through_recovery(w, failure), seen);
            if (problem.length > 0) {
                return report(e, w, describe(e.before, failure).c_str, problem);
            }
        }
        return {};
    }
}

// ============================================================================
// directed
// ============================================================================
TEST_CASE("every failure at every event leaves every answered commit", "[plexdb.pager.faults][directed]") {
    struct Schedule {
        const char* name;
        Workload    workload;
    };
    const SimLatency overlapping{
        .access = {.start = 10,  .end = 60},
        .sync   = {.start = 50, .end = 200}
    };
    const Schedule schedules[] = {
        {      "one WAL, one writer",                                            {.writers = 1, .txs_per_writer = 12, .two_wals = false}},
        {     "two WALs, one writer",                                                               {.writers = 1, .txs_per_writer = 12}},
        { "one WAL, writers overlap",     {.writers = 3, .txs_per_writer = 4, .two_wals = false, .think_us = 20, .latency = overlapping}},
        {"two WALs, writers overlap", {.writers = 3, .txs_per_writer = 5, .checkpoint_every = 2, .think_us = 20, .latency = overlapping}},
    };
    for (const Schedule& s : schedules) {
        SimDisk disk = empty_disk();
        Life    life;
        run_life(life, disk, s.workload, Promise{}, 0);
        if (life.problem.length > 0) {
            FAIL(s.name << ": " << life.problem.c_str << "\n"
                        << trace(disk, life.io.history, life.io.history.events.length).c_str);
        }
        DynamicTaggedSet<U64> seen;
        Ending                e{.life = life, .at = 0, .before = empty_disk()};
        for (; e.at < life.io.history.events.length; e.at++) {
            const SimEvent& event = life.io.history.events[e.at];
            if (e.at >= life.opened_at && matters(life.io.history, event)) {
                AutoString8 problem = check_every_failure(e, s.workload, Promise{}, 0, seen);
                if (problem.length > 0) {
                    FAIL(s.name << ": " << problem.c_str);
                }
            }
            replay(e.before, life.io.history, event);
        }
        AutoString8 problem = check_every_failure(e, s.workload, Promise{}, 0, seen);
        if (problem.length > 0) {
            FAIL(s.name << ": " << problem.c_str);
        }
    }
}

// the failures above assume both: that the process stops, and that it answers nobody first
TEST_CASE("an operation that fails stops the process before it answers a commit", "[plexdb.pager.faults][directed]") {
    SimDisk        disk = empty_disk();
    const Workload w{
        .seed = 3, .writers = 3, .txs_per_writer = 3, .latency = {.access = {.start = 1, .end = 50}, .sync = {.start = 1, .end = 500}}
    };
    Life life;
    run_life(life, disk, w, Promise{}, 0);
    REQUIRE(life.problem == "");

    for (U64 at = 0; at < life.io.history.events.length; at++) {
        const SimEvent& event = life.io.history.events[at];
        const SimOp&    op    = life.io.history.ops[event.op];
        if (!event.completes || op.kind == SimOpKind::Delay) {
            continue;
        }
        SimDisk failed_disk = empty_disk();
        Life    failed;
        failed.io.results = [id = op.id](const SimOp& other) {
            return other.id == id ? os::FileResult{.error = os::FileError::Device} : complete_result(other);
        };
        run_life(failed, failed_disk, w, Promise{}, 0);
        INFO(describe(disk, op).c_str);
        CHECK(contains(failed.problem, "failed: the storage device failed"));
        CHECK((failed.commits.length == 0 || newest_acked(failed) <= promise_at(life, Promise{}, at).acked));
    }
}

namespace {
    // creates the database on `start`, then retries after every failure at every event, `failures` deep
    AutoString8 interrupt_creation(const SimDisk& start, U64 failures, U64 depth, DynamicTaggedSet<U64>& seen) {
        const Workload nothing{};
        SimDisk        disk = start;
        Life           life;
        run_life(life, disk, nothing, Promise{}, depth);
        if (life.problem.length > 0) {
            return life.problem + "\n" + trace(disk, life.io.history, life.io.history.events.length);
        }
        Ending e{.life = life, .at = 0, .before = start};
        for (; e.at < life.io.history.events.length; e.at++) {
            const SimEvent& event = life.io.history.events[e.at];
            if (matters(life.io.history, event)) {
                const SimOp* completing = completing_at(life, e.at);
                for (U64 n = 0; n < failure_count(e.before, completing); n++) {
                    SimFailure failure = nth_failure(e.before, completing, n);
                    SimDisk    left    = after_failure(e.before, completing, failure);
                    if (!try_insert(seen, hash_of(left) ^ hash(failures))) {
                        continue;
                    }
                    AutoString8 problem;
                    if (failures > 1) {
                        problem = interrupt_creation(left, failures - 1, depth + 1, seen);
                    } else {
                        // stays usable
                        Workload use{.writers = 1, .txs_per_writer = 1};
                        Life     next;
                        run_life(next, left, use, Promise{}, depth + 1);
                        Promise promise = promise_at(next, Promise{}, next.io.history.events.length);
                        problem         = next.problem;
                        if (problem.length == 0) {
                            SimDisk off = after_failure(left, nullptr, {.kind = SimFailureKind::PowerLoss, .outcome = 0});
                            Life    last;
                            run_life(last, off, nothing, promise, depth + 2);
                            problem = last.problem;
                        }
                    }
                    if (problem.length > 0) {
                        return report(e, nothing, describe(e.before, failure).c_str, problem);
                    }
                }
            }
            replay(e.before, life.io.history, event);
        }
        return {};
    }
}

TEST_CASE("a database opens after any two failures while it was created", "[plexdb.pager.faults][directed]") {
    DynamicTaggedSet<U64> seen;
    AutoString8           problem = interrupt_creation(empty_disk(), 2, 0, seen);
    if (problem.length > 0) {
        FAIL(problem.c_str);
    }
}

// ============================================================================
// random
// ============================================================================
namespace {
    U64 pick(SimRng& rng, std::initializer_list<U64> values) {
        return values.begin()[below(rng, values.size())];
    }

    Workload random_workload(SimRng& rng, U64 max_txs) {
        Workload w;
        w.seed              = next(rng) >> 8;
        w.writers           = 1 + below(rng, 5);
        w.txs_per_writer    = min(1 + below(rng, 8), max_txs);
        w.readers           = below(rng, 3);
        w.checkpoint_every  = pick(rng, {1, 2, 4, 1000});
        w.cache_pages       = pick(rng, {1, 4, 65536});
        w.checkpoint_writes = pick(rng, {1, 2, 8});
        w.wal_pages         = pick(rng, {4, 12, 64});
        w.think_us          = pick(rng, {0, 10, 300});
        w.latency.access    = {.start = 1, .end = pick(rng, {1, 20, 200})};
        w.latency.sync      = {.start = 1, .end = pick(rng, {1, 100, 1000})};
        return w;
    }

    // operations in flight at a point of a history
    struct InFlight {
        const SimHistory& history;
        DynamicArray<U64> ops;
        const SimDisk&    disk;
        bool              opened;
    };

    U64 count(const InFlight& f, auto&& matches) {
        U64 n = 0;
        for (U64 op : f.ops) {
            n += U64(matches(f.history.ops[op]));
        }
        return n;
    }

    bool is_wal(const SimOp& op) {
        return op.kind != SimOpKind::Delay && op.file > 0;
    }

    U64 count_wal(const InFlight& f, SimOpKind kind) {
        return count(f, [kind](const SimOp& op) { return op.kind == kind && is_wal(op); });
    }

    U64 count_db(const InFlight& f, SimOpKind kind) {
        return count(f, [kind](const SimOp& op) { return op.kind == kind && !is_wal(op); });
    }

    bool commit_written_during_checkpoint(const InFlight& f) {
        return count_wal(f, SimOpKind::Write) > 0 && count_db(f, SimOpKind::Write) > 0;
    }

    bool commit_synced_during_checkpoint(const InFlight& f) {
        return count_wal(f, SimOpKind::Sync) > 0 && count_db(f, SimOpKind::Write) > 0;
    }

    bool both_wals_synced(const InFlight& f) {
        return f.opened && count_wal(f, SimOpKind::Sync) > 1;
    }

    bool db_synced_during_commit(const InFlight& f) {
        return count_db(f, SimOpKind::Sync) > 0 && count_wal(f, SimOpKind::Write) + count_wal(f, SimOpKind::Sync) > 0;
    }

    bool several_db_writes(const InFlight& f) {
        return count_db(f, SimOpKind::Write) > 1;
    }

    bool wal_header_written(const InFlight& f) {
        return f.opened && count(f, [](const SimOp& op) { return op.kind == SimOpKind::Write && is_wal(op) && op.range.start < 2 * PAGE_SIZE; }) > 0;
    }

    bool wal_resized_unsynced(const InFlight& f) {
        for (const SimWrite& w : f.disk.unsynced) {
            bool grows = w.op.range.end > f.disk.files[w.op.file].durable.length;
            if (f.opened && is_wal(w.op) && (grows || w.op.kind == SimOpKind::Resize)) {
                return true;
            }
        }
        return false;
    }

    bool flush_waits(const InFlight& f) {
        return f.opened && count(f, [](const SimOp& op) { return op.kind == SimOpKind::Delay; }) > 0 && f.disk.unsynced.length > 0;
    }

    bool recovery_writes(const InFlight& f) {
        return !f.opened && f.disk.unsynced.length > 0;
    }

    // states with several operations at once; each must be reached
    struct Moment {
        const char* name;
        bool (*holds)(const InFlight&);
    };

    constexpr Moment MOMENTS[] = {
        { "a commit is written while a checkpoint writes the db file", commit_written_during_checkpoint},
        {  "a commit is synced while a checkpoint writes the db file",  commit_synced_during_checkpoint},
        {                              "both WALs are synced at once",                 both_wals_synced},
        {"a checkpoint syncs the db file while a commit is in flight",          db_synced_during_commit},
        {                      "several db file writes are in flight",                several_db_writes},
        {                                   "a WAL header is written",               wal_header_written},
        {                  "a WAL grows or shrinks and is not synced",             wal_resized_unsynced},
        {                       "a flush waits for writers to return",                      flush_waits},
        {                 "recovery has writes in flight or unsynced",                  recovery_writes},
    };
    constexpr U64 MOMENT_COUNT = sizeof(MOMENTS) / sizeof(MOMENTS[0]);

    void track(DynamicArray<U64>& in_flight, const SimEvent& event) {
        if (event.completes) {
            remove_value(in_flight, event.op);
        } else {
            push_back(in_flight, event.op);
        }
    }

    // failure at `e`, described by `text`
    SimDisk random_failure(const Ending& e, SimRng& rng, AutoString8& text, bool& through_recovery, const Workload& w) {
        if (one_in(rng, 3)) {
            text             = "power lost, unsynced sectors kept at random"_as;
            through_recovery = true;
            return after_random_power_loss(e.before, rng);
        }
        const SimOp* completing = completing_at(e.life, e.at);
        SimFailure   failure    = nth_failure(e.before, completing, below(rng, failure_count(e.before, completing)));
        text                    = describe(e.before, failure);
        through_recovery        = holds_through_recovery(w, failure);
        return after_failure(e.before, completing, failure);
    }

    // `check(seed, max_txs)` for every seed; reports the fewest transactions that fail
    template<typename Check>
    void for_each_seed(U64 count, Check check) {
        constexpr U64 MAX_TXS = 8;
        Seeds         seeds   = seeds_to_run(count);
        for (U64 seed = seeds.first; seed < seeds.first + seeds.count; seed++) {
            AutoString8 problem = check(seed, MAX_TXS);
            if (problem.length == 0) {
                continue;
            }
            for (U64 txs = 1; txs < MAX_TXS; txs++) {
                AutoString8 shorter = check(seed, txs);
                if (shorter.length > 0) {
                    problem = shorter;
                    break;
                }
            }
            FAIL("seed " << seed << ", reproduce with PLEXDB_TEST_SEED=" << seed << "\n"
                         << problem.c_str);
        }
    }
}

// ============================================================================
// random workloads, failures aimed at those states
// ============================================================================
TEST_CASE("failures while several operations overlap leave every answered commit", "[plexdb.pager.faults][random_directed]") {
    U64 hits[MOMENT_COUNT] = {};

    for_each_seed(60, [&](U64 seed, U64 max_txs) -> AutoString8 {
        SimRng   rng = rng_of(seed);
        Workload w   = random_workload(rng, max_txs);
        w.two_wals   = !one_in(rng, 4);
        SimDisk disk = empty_disk();
        Life    life;
        run_life(life, disk, w, Promise{}, 0);
        const SimHistory& history = life.io.history;
        if (life.problem.length > 0) {
            return describe(w) + "\n" + life.problem + "\n" + trace(disk, history, history.events.length);
        }

        // a random event per state, equally likely
        U64      chosen[MOMENT_COUNT];
        U64      seen_moments[MOMENT_COUNT] = {};
        SimDisk  replayed                   = empty_disk();
        InFlight f{.history = history, .ops = {}, .disk = replayed, .opened = false};
        for (U64 at = 0; at < history.events.length; at++) {
            f.opened = at >= life.opened_at;
            for (U64 m = 0; m < MOMENT_COUNT; m++) {
                if (MOMENTS[m].holds(f) && one_in(rng, ++seen_moments[m])) {
                    chosen[m] = at;
                }
            }
            track(f.ops, history.events[at]);
            replay(replayed, history, history.events[at]);
        }

        DynamicTaggedSet<U64> seen;
        Ending                e{.life = life, .at = 0, .before = empty_disk()};
        for (; e.at < history.events.length; e.at++) {
            for (U64 m = 0; m < MOMENT_COUNT; m++) {
                if (seen_moments[m] == 0 || chosen[m] != e.at) {
                    continue;
                }
                hits[m]++;
                for (U64 attempt = 0; attempt < 4; attempt++) {
                    AutoString8 failure;
                    bool        through_recovery = true;
                    SimDisk     left             = random_failure(e, rng, failure, through_recovery, w);
                    AutoString8 problem          = check_recovery(left, w, promise_at(life, Promise{}, e.at), 1, through_recovery, seen);
                    if (problem.length > 0) {
                        return fmt("%s\n%s", MOMENTS[m].name, report(e, w, failure.c_str, problem).c_str);
                    }
                }
            }
            replay(e.before, history, history.events[e.at]);
        }
        return {};
    });

    for (U64 m = 0; m < MOMENT_COUNT; m++) {
        INFO(MOMENTS[m].name << ": " << hits[m] << " times");
        CHECK((hits[m] > 0 || seeds_to_run(1).first != 1));
    }
}

// ============================================================================
// random workloads and failures, successive lives on one disk
// ============================================================================
TEST_CASE("a database that keeps failing keeps every answered commit", "[plexdb.pager.faults][random]") {
    for_each_seed(400, [](U64 seed, U64 max_txs) -> AutoString8 {
        constexpr U64 LIVES = 5;
        SimRng        rng   = rng_of(seed);
        SimDisk       disk  = empty_disk();
        Promise       promise;
        AutoString8   story;
        // @note same files every life, so open() checks are shared
        bool two_wals = !one_in(rng, 4);
        for (U64 n = 0; n < LIVES; n++) {
            Workload w  = random_workload(rng, max_txs);
            w.two_wals  = two_wals;
            w.writers   = n + 1 == LIVES ? 0 : w.writers;
            SimDisk ran = disk;
            Life    life;
            run_life(life, ran, w, promise, n);
            const SimHistory& history = life.io.history;
            if (life.problem.length > 0) {
                return fmt(
                    "%slife %llu: %s\n%s:\n%s", story.c_str, n, describe(w).c_str, life.problem.c_str,
                    trace(ran, history, history.events.length).c_str
                );
            }
            Ending e{.life = life, .at = below(rng, history.events.length + 1), .before = disk};
            for (U64 at = 0; at < e.at; at++) {
                replay(e.before, history, history.events[at]);
            }
            AutoString8 failure;
            bool        through_recovery = true;
            SimDisk     left             = random_failure(e, rng, failure, through_recovery, w);
            // @note a lone WAL after a failed sync is only promised once recovery completes
            if (!through_recovery) {
                failure = "power lost, unsynced sectors kept at random"_as;
                left    = after_random_power_loss(e.before, rng);
            }
            story += fmt("life %llu: %s\n", n, report(e, w, failure.c_str, AutoString8{}).c_str);
            promise = promise_at(life, promise, e.at);
            disk    = left;
        }
        return {};
    });
}

// ============================================================================
// files that open() refuses
// ============================================================================
namespace {
    // a valid database, with nothing left to recover from its WALs
    SimDisk used_disk(U64 seed) {
        SimDisk disk = empty_disk();
        Life    life;
        run_life(life, disk, {.seed = seed, .writers = 1, .txs_per_writer = 3}, Promise{}, seed);
        REQUIRE(life.problem == "");
        Life recovery;
        run_life(recovery, disk, {}, promise_at(life, Promise{}, life.io.history.events.length), seed + 1);
        REQUIRE(recovery.problem == "");
        return disk;
    }

    // refusal message, or empty when it opens
    AutoString8 refusal(SimDisk& disk) {
        Life life;
        run_life(life, disk, {}, Promise{}, 9);
        return life.problem;
    }
}

TEST_CASE("files that may hold data are refused, never replaced", "[plexdb.pager.faults][directed]") {
    SimDisk           disk = used_disk(1);
    DynamicArray<U8>& db   = disk.files[0].current;
    DynamicArray<U8>& wal  = disk.files[1].current;
    AutoString8       reason;

    SECTION("a damaged header") {
        db[sizeof(pager::HEADER_MAGIC) + 4] ^= 0xFF;
        reason = "database header is damaged";
    }
    SECTION("a zeroed header") {
        os::memory_zero(db.ptr, PAGE_SIZE);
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
        wal    = used_disk(2).files[1].current;
        reason = "WAL file belongs to another database";
    }
    SECTION("a damaged extent") {
        db[pager::EXTENT_PAGE * PAGE_SIZE] -= 1;
        reason = "database extent is damaged";
    }
    U64 byte_count = db.length;
    CHECK(refusal(disk) == reason);
    CHECK(db.length == byte_count);
}
