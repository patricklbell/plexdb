#include <catch2/catch_test_macros.hpp>
#include <coroutine>

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.pager;
import plexdb.pager.types;
import plexdb.coroutine;
import plexdb.test.pager_helpers;

import cql.engine;
import cql.parsers;

using namespace plexdb;
using namespace cql;

namespace {
    // syncs suspend until opened, so a commit can be held between publishing and durability
    struct SyncGate {
        bool                                  closed = true;
        DynamicArray<std::coroutine_handle<>> pending;
    };

    aio::FileIOContext gated_context(SyncGate* gate) {
        return aio::FileIOContext{
            aio::FileReadFunctor{[](os::Handle f, Rng1U64 rng, void* out) -> coroutine::Task<> {
                os::file_read(f, rng, out);
                co_return;
            }},
            aio::FileWriteFunctor{[](os::Handle f, Rng1U64 rng, const void* in) -> coroutine::Task<> {
                os::file_write(f, rng, in);
                co_return;
            }},
            aio::FileSyncFunctor{[gate](os::Handle f) -> coroutine::Task<> {
                if (gate->closed) {
                    co_await coroutine::Awaitable{
                        [gate](std::coroutine_handle<> h) { push_back(gate->pending, h); },
                        []() {
                        }
                    };
                }
                os::file_sync(f);
            }},
        };
    }

    void open(SyncGate& gate) {
        gate.closed = false;
        while (gate.pending.length > 0) {
            auto h = gate.pending[gate.pending.length - 1];
            pop_back(gate.pending);
            h.resume();
        }
    }

    coroutine::Task<> create_database(Pager* p) {
        pager::Transaction tx{p};
        co_await pager::begin(tx);
        co_await engine::create_database(*p);
        co_await pager::commit(tx);
    }

    coroutine::Task<bool> run(engine::ShardStorage* shard, engine::Catalog* catalog, String8 cql) {
        auto pr = parsers::parse(cql);
        if (!pr.statement) {
            co_return false;
        }
        AutoString8 keyspace{""};
        auto        result = co_await engine::execute(*shard, *catalog, *pr.statement, keyspace);
        if (result.deferred_tx.started_transaction) {
            co_await pager::commit(result.deferred_tx);
        }
        co_return result.status == engine::ExecutionStatus::Success;
    }

    struct Database {
        os::File             db{os::file_tmp()};
        os::File             wal{os::file_tmp()};
        Pager                pager;
        engine::Catalog*     catalog = nullptr;
        engine::ShardStorage shard{};

        Database() {
            pager = create_test_pager(static_cast<os::Handle>(db), pager::WalFiles{static_cast<os::Handle>(wal)}, 4_kb, pager::Config{.checkpoint_interval = MAX_U64});
            drive_test_pager(create_database(&pager));
            // @note heap: the prepared cache is large for a stack
            catalog = new (os::allocate_zero(sizeof(engine::Catalog))) engine::Catalog{};
            shard   = engine::ShardStorage{.pager = &pager, .virtual_tables = {}};
            drive_test_pager(engine::load_catalog(*catalog, pager));
        }

        ~Database() {
            pager.file_io_ctx = &g_test_sync_file_io_ctx;
            catalog->~Catalog();
            os::deallocate(catalog);
            destroy_test_pager(pager);
        }

        bool exec(String8 cql) {
            return drive_test_pager(run(&shard, catalog, cql));
        }
    };
}

TEST_CASE("a failed statement has no effect", "[cql.engine][isolation]") {
    Database d;
    REQUIRE(d.exec("CREATE KEYSPACE ks;"));
    REQUIRE(d.exec("CREATE TABLE ks.t (k int PRIMARY KEY, v int);"));

    U64 before = d.pager.visible_seq;
    CHECK(!d.exec("BEGIN BATCH INSERT INTO ks.t (k, v) VALUES (1, 1); INSERT INTO ks.missing (k) VALUES (2); APPLY BATCH;"));
    CHECK(d.pager.visible_seq == before);

    CHECK(!d.exec("CREATE TABLE ks.u (k int PRIMARY KEY, v int, v text);"));
    CHECK(d.pager.visible_seq == before);
    CHECK(d.exec("CREATE TABLE ks.u (k int PRIMARY KEY);"));
}

TEST_CASE("requests waiting on DDL run against the schema it publishes", "[cql.engine][isolation]") {
    Database d;
    REQUIRE(d.exec("CREATE KEYSPACE ks;"));
    REQUIRE(d.exec("CREATE TABLE ks.t (k int PRIMARY KEY, v int);"));

    SyncGate           gate{};
    aio::FileIOContext gated = gated_context(&gate);
    d.pager.file_io_ctx      = &gated;

    auto drop = run(&d.shard, d.catalog, "DROP TABLE ks.t;");
    drop.resume();
    REQUIRE(!drop.done());
    auto insert = run(&d.shard, d.catalog, "INSERT INTO ks.t (k, v) VALUES (1, 1);");
    insert.resume();
    auto query = run(&d.shard, d.catalog, "SELECT * FROM ks.t;");
    query.resume();
    REQUIRE(!insert.done());
    REQUIRE(!query.done());

    open(gate);
    REQUIRE(drop.done());
    REQUIRE(insert.done());
    REQUIRE(query.done());
    CHECK(drop.value());
    CHECK(!insert.value());
    CHECK(!query.value());
}
