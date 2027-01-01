#include <catch2/catch_test_macros.hpp>
#include <coroutine>

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.pager;
import plexdb.pager.types;
import plexdb.coroutine;
import plexdb.test.pager_helpers;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.engine;
import cql.engine.schema;
import cql.test.engine_helpers;

using namespace plexdb;
using namespace cql;
using namespace cql::test;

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

    struct Outcomes {
        bool drop   = false;
        bool revoke = false;
        bool insert = true;
        bool query  = true;
    };

    coroutine::Task<> execute_into(engine::Database* database, String8 cql, bool* out, engine::RequestOptions options = {}) {
        *out = succeeded(co_await execute(*database, cql, discard_rows(), options));
    }

    // an INSERT and a SELECT arrive while a DROP TABLE's commit is held at its fsync
    coroutine::Task<> drop_while_others_wait(Database& d, SyncGate& gate, Outcomes& outcomes) {
        coroutine::JobSet drop;
        coroutine::start(drop, execute_into(&d.database, "DROP TABLE ks.t;", &outcomes.drop));
        co_await settle();
        REQUIRE(coroutine::running(drop));
        coroutine::JobSet insert;
        coroutine::start(insert, execute_into(&d.database, "INSERT INTO ks.t (k, v) VALUES (1, 1);", &outcomes.insert));
        coroutine::JobSet query;
        coroutine::start(query, execute_into(&d.database, "SELECT * FROM ks.t;", &outcomes.query));
        co_await settle();
        REQUIRE(coroutine::running(insert));
        REQUIRE(!coroutine::running(query));

        co_await open(gate);
        REQUIRE(!coroutine::running(drop));
        REQUIRE(!coroutine::running(insert));
        REQUIRE(!coroutine::running(query));
    }

    // alice's INSERT and SELECT arrive while the commit of a REVOKE from alice is held at its fsync
    coroutine::Task<> revoke_while_others_wait(Database& d, SyncGate& gate, Outcomes& outcomes) {
        coroutine::JobSet revoke;
        coroutine::start(revoke, execute_into(&d.database, "REVOKE ALL ON ks.t FROM alice;", &outcomes.revoke, {.timestamp_us = {}, .user = String8("admin")}));
        co_await settle();
        REQUIRE(coroutine::running(revoke));
        coroutine::JobSet insert;
        coroutine::start(insert, execute_into(&d.database, "INSERT INTO ks.t (k, v) VALUES (1, 1);", &outcomes.insert, {.timestamp_us = {}, .user = String8("alice")}));
        coroutine::JobSet query;
        coroutine::start(query, execute_into(&d.database, "SELECT * FROM ks.t;", &outcomes.query, {.timestamp_us = {}, .user = String8("alice")}));
        co_await settle();
        REQUIRE(!coroutine::running(query));

        co_await open(gate);
        REQUIRE(!coroutine::running(revoke));
        REQUIRE(!coroutine::running(insert));
    }
}

TEST_CASE("a failed statement has no effect", "[cql.engine][isolation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int);");

    U64 before = d.pager.marks.visible;
    failure_of(d, "BEGIN BATCH INSERT INTO ks.t (k, v) VALUES (1, 1); INSERT INTO ks.missing (k) VALUES (2); APPLY BATCH;");
    CHECK(d.pager.marks.visible == before);

    failure_of(d, "CREATE TABLE ks.u (k int PRIMARY KEY, v int, v text);");
    CHECK(d.pager.marks.visible == before);
    exec(d, "CREATE TABLE ks.u (k int PRIMARY KEY);");
}

TEST_CASE("a write after DDL uses its schema; a read during it sees the state before it", "[cql.engine][isolation]") {
    SyncGate           gate{};
    aio::FileIOContext gated = gated_context(&gate); // outlives the database, which closes through it
    Database           d({.checkpoint_interval = MAX_U64});
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int);");
    d.pager.storage.io = &gated;

    Outcomes outcomes;
    run_test_task(drop_while_others_wait(d, gate, outcomes));
    CHECK(outcomes.drop);
    CHECK(!outcomes.insert);
    CHECK(outcomes.query);
}

TEST_CASE("a write after a REVOKE is refused; a read during it sees the permissions before it", "[cql.engine][isolation][auth]") {
    SyncGate           gate{};
    aio::FileIOContext gated = gated_context(&gate); // outlives the database, which closes through it
    Database           d({.checkpoint_interval = MAX_U64});
    run_test_task(engine::create_superuser_if_missing(d.database, "admin", "secret"));
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int);");
    exec(d, "CREATE ROLE alice;", "admin");
    exec(d, "GRANT ALL ON ks.t TO alice;", "admin");
    d.pager.storage.io = &gated;

    Outcomes outcomes;
    run_test_task(revoke_while_others_wait(d, gate, outcomes));
    CHECK(outcomes.revoke);
    CHECK(!outcomes.insert);
    CHECK(outcomes.query);
}

namespace {
    bool has_table(engine::SchemaPin& pin, String8 table) {
        schema::Keyspace* ks = schema::read_keyspace(pin.version->value, "ks").value;
        return ks != nullptr && schema::read_table(*ks, table).value != nullptr;
    }

    coroutine::Task<> read_across_ddl(Database& d) {
        pager::ReadTx reader = co_await pager::begin_read(d.pager);
        U64           snap   = pager::read_snapshot(reader);
        REQUIRE(succeeded(co_await execute(d.database, "CREATE TABLE ks.u (k int PRIMARY KEY);", discard_rows())));
        REQUIRE(succeeded(co_await execute(d.database, "CREATE TABLE ks.w (k int PRIMARY KEY);", discard_rows())));

        engine::SchemaPin seen = engine::pin_at(d.database.schemas, snap);
        CHECK(has_table(seen, "t"));
        CHECK(!has_table(seen, "u"));
        engine::SchemaPin newest = engine::pin(d.database.schemas);
        CHECK(has_table(newest, "u"));
        CHECK(has_table(newest, "w"));

        engine::prune(d.database.schemas, pager::oldest_snapshot(d.pager));
        CHECK(newest.version->previous.version != nullptr);
        pager::end(reader);
        engine::prune(d.database.schemas, pager::oldest_snapshot(d.pager));
        CHECK(newest.version->previous.version == nullptr);
    }
}

TEST_CASE("a read transaction keeps the schema of its snapshot across later DDL", "[cql.engine][isolation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int);");
    run_test_task(read_across_ddl(d));
}
