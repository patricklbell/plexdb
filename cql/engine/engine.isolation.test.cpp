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
        bool                 closed = true;
        coroutine::WaitQueue pending;
    };

    aio::FileIOContext gated_context(SyncGate* gate) {
        return test_io_context(
            aio::FileReadFunctor{[](os::Handle f, Rng1U64 rng, void* out) -> coroutine::Task<> {
                os::file_read(f, rng, out);
                co_return;
            }},
            aio::FileWriteFunctor{[](os::Handle f, Rng1U64 rng, const void* in) -> coroutine::Task<> {
                os::file_write(f, rng, in);
                co_return;
            }},
            aio::FileSyncFunctor{[gate](os::Handle f) -> coroutine::Task<> {
                while (gate->closed) {
                    co_await coroutine::wait(gate->pending);
                }
                os::file_sync(f);
            }}
        );
    }

    coroutine::Task<> open(SyncGate& gate) {
        gate.closed = false;
        coroutine::wake_all(gate.pending);
        co_await settle();
    }

    coroutine::Task<bool> execute(engine::ShardStorage* shard, engine::Catalog* catalog, String8 cql) {
        auto pr = parsers::parse(cql);
        if (!pr.statement) {
            co_return false;
        }
        AutoString8 keyspace{""};
        auto        result = co_await engine::execute(*shard, *catalog, *pr.statement, keyspace);
        pager::end(result.read_tx);
        co_return result.status == engine::ExecutionStatus::Success;
    }

    struct Database {
        os::File             db{os::file_tmp()};
        os::File             wal{os::file_tmp()};
        Pager                pager;
        engine::Catalog*     catalog = nullptr;
        engine::ShardStorage shard{};

        Database() {
            run_test_task(create_test_pager(pager, pager::PagerFiles{
                                                       .db = db, .wal = {os::Handle(wal), os::zero_handle()}
            },
                                            4_kb, pager::Config{.checkpoint_interval = MAX_U64}));
            run_test_task(engine::create_database(pager));
            // @note heap: the prepared cache is large for a stack
            catalog = new (os::allocate_zero(sizeof(engine::Catalog))) engine::Catalog{};
            shard   = engine::ShardStorage{.pager = &pager, .virtual_tables = {}};
            run_test_task(engine::load_catalog(*catalog, pager));
        }

        ~Database() {
            pager.storage.io = &g_test_sync_file_io_ctx;
            catalog->~Catalog();
            os::deallocate(catalog);
            run_test_task(close_test_pager(pager));
        }

        bool exec(String8 cql) {
            return run_test_task(execute(&shard, catalog, cql));
        }
    };
}

namespace {
    struct Outcomes {
        bool drop   = false;
        bool insert = true;
        bool query  = true;
    };

    coroutine::Task<> execute_into(engine::ShardStorage* shard, engine::Catalog* catalog, String8 cql, bool* out) {
        *out = co_await execute(shard, catalog, cql);
    }

    // an INSERT and a SELECT arrive while a DROP TABLE's commit is held at its fsync
    coroutine::Task<> drop_while_others_wait(Database& d, SyncGate& gate, Outcomes& outcomes) {
        coroutine::Job drop;
        coroutine::start(drop, execute_into(&d.shard, d.catalog, "DROP TABLE ks.t;", &outcomes.drop));
        co_await settle();
        REQUIRE(coroutine::running(drop));
        coroutine::Job insert;
        coroutine::start(insert, execute_into(&d.shard, d.catalog, "INSERT INTO ks.t (k, v) VALUES (1, 1);", &outcomes.insert));
        coroutine::Job query;
        coroutine::start(query, execute_into(&d.shard, d.catalog, "SELECT * FROM ks.t;", &outcomes.query));
        co_await settle();
        REQUIRE(coroutine::running(insert));
        REQUIRE(!coroutine::running(query));

        co_await open(gate);
        REQUIRE(!coroutine::running(drop));
        REQUIRE(!coroutine::running(insert));
        REQUIRE(!coroutine::running(query));
    }
}

TEST_CASE("a failed statement has no effect", "[cql.engine][isolation]") {
    Database d;
    REQUIRE(d.exec("CREATE KEYSPACE ks;"));
    REQUIRE(d.exec("CREATE TABLE ks.t (k int PRIMARY KEY, v int);"));

    U64 before = d.pager.marks.visible;
    CHECK(!d.exec("BEGIN BATCH INSERT INTO ks.t (k, v) VALUES (1, 1); INSERT INTO ks.missing (k) VALUES (2); APPLY BATCH;"));
    CHECK(d.pager.marks.visible == before);

    CHECK(!d.exec("CREATE TABLE ks.u (k int PRIMARY KEY, v int, v text);"));
    CHECK(d.pager.marks.visible == before);
    CHECK(d.exec("CREATE TABLE ks.u (k int PRIMARY KEY);"));
}

TEST_CASE("a write after DDL uses its schema; a read during it sees the state before it", "[cql.engine][isolation]") {
    Database d;
    REQUIRE(d.exec("CREATE KEYSPACE ks;"));
    REQUIRE(d.exec("CREATE TABLE ks.t (k int PRIMARY KEY, v int);"));

    SyncGate           gate{};
    aio::FileIOContext gated = gated_context(&gate);
    d.pager.storage.io       = &gated;

    Outcomes outcomes;
    run_test_task(drop_while_others_wait(d, gate, outcomes));
    CHECK(outcomes.drop);
    CHECK(!outcomes.insert);
    CHECK(outcomes.query);
}

namespace {
    bool has_table(engine::SchemaPin& pin, String8 table) {
        schema::Keyspace* ks = schema::read_keyspace(pin.version->schema, "ks").value;
        return ks != nullptr && schema::read_table(*ks, table).value != nullptr;
    }

    coroutine::Task<> read_across_ddl(Database& d) {
        pager::ReadTx reader = co_await pager::begin_read(d.pager);
        U64           snap   = pager::read_snapshot(reader);
        REQUIRE(co_await execute(&d.shard, d.catalog, "CREATE TABLE ks.u (k int PRIMARY KEY);"));
        REQUIRE(co_await execute(&d.shard, d.catalog, "CREATE TABLE ks.w (k int PRIMARY KEY);"));

        engine::SchemaPin seen = engine::pin_at(d.catalog->schemas, snap);
        CHECK(has_table(seen, "t"));
        CHECK(!has_table(seen, "u"));
        engine::SchemaPin newest = engine::pin(d.catalog->schemas);
        CHECK(has_table(newest, "u"));
        CHECK(has_table(newest, "w"));

        engine::prune(d.catalog->schemas, pager::oldest_snapshot(d.pager));
        CHECK(newest.version->previous.version != nullptr);
        pager::end(reader);
        engine::prune(d.catalog->schemas, pager::oldest_snapshot(d.pager));
        CHECK(newest.version->previous.version == nullptr);
    }
}

TEST_CASE("a read transaction keeps the schema of its snapshot across later DDL", "[cql.engine][isolation]") {
    Database d;
    REQUIRE(d.exec("CREATE KEYSPACE ks;"));
    REQUIRE(d.exec("CREATE TABLE ks.t (k int PRIMARY KEY, v int);"));
    run_test_task(read_across_ddl(d));
}
