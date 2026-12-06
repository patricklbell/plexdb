#include <catch2/catch_test_macros.hpp>
#include <coroutine>

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.engine;
import cql.test.engine_helpers;

using namespace plexdb;
using namespace cql;
using namespace cql::test;

namespace {
    AutoString8 keyspace_options(Database& d) {
        auto rows = select(d, "SELECT durable_writes, replication FROM system_schema.keyspaces WHERE keyspace_name = 'ks';");
        REQUIRE(rows.rows.length == 1);
        return rows.rows[0];
    }

    engine::FailureKind failure_kind(Database& d, String8 cql) {
        INFO(cql);
        auto result = run(d, cql, discard_rows());
        REQUIRE(type_matches_tag<engine::Failure>(result));
        return get<engine::Failure>(result).kind;
    }
}

TEST_CASE("ALTER KEYSPACE changes replication durably", "[cql][engine][keyspace]") {
    Database d;
    exec(d, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};");
    AutoString8 before = keyspace_options(d);

    exec(d, "ALTER KEYSPACE ks WITH replication = {'class': 'NetworkTopologyStrategy', 'datacenter1': 3};");
    AutoString8 after = keyspace_options(d);
    CHECK(after != before);
    CHECK(after == "1, {datacenter1: 3, class: org.apache.cassandra.locator.NetworkTopologyStrategy}");

    reopen(d);
    CHECK(keyspace_options(d) == after);
}

TEST_CASE("ALTER KEYSPACE keeps the options it does not set", "[cql][engine][keyspace]") {
    Database d;
    exec(d, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 2};");

    exec(d, "ALTER KEYSPACE ks WITH durable_writes = false;");
    CHECK(keyspace_options(d) == "0, {class: org.apache.cassandra.locator.SimpleStrategy, replication_factor: 2}");

    exec(d, "ALTER KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 3};");
    CHECK(keyspace_options(d) == "0, {class: org.apache.cassandra.locator.SimpleStrategy, replication_factor: 3}");

    reopen(d);
    CHECK(keyspace_options(d) == "0, {class: org.apache.cassandra.locator.SimpleStrategy, replication_factor: 3}");
}

TEST_CASE("A rejected ALTER KEYSPACE changes nothing", "[cql][engine][keyspace]") {
    Database d;
    exec(d, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 2};");
    AutoString8 before = keyspace_options(d);

    CHECK(failure_kind(d, "ALTER KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 0};") == engine::FailureKind::ConfigError);
    CHECK(failure_kind(d, "ALTER KEYSPACE ks WITH replication = {'class': 'SimpleStrategy'};") == engine::FailureKind::ConfigError);
    CHECK(failure_kind(d, "ALTER KEYSPACE ks WITH durable_writes = false AND speed = 'fast';") == engine::FailureKind::ConfigError);
    CHECK(failure_kind(d, "ALTER KEYSPACE system WITH durable_writes = false;") == engine::FailureKind::Invalid);
    CHECK(failure_kind(d, "ALTER KEYSPACE missing WITH durable_writes = false;") == engine::FailureKind::Invalid);
    CHECK(keyspace_options(d) == before);

    reopen(d);
    CHECK(keyspace_options(d) == before);
}
