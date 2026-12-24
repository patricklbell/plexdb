#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.tagged_union;

import cql.engine;
import cql.test.engine_helpers;

using namespace plexdb;
using namespace cql;
using namespace cql::test;

namespace {
    AutoString8 statement(String8 format_before, const AutoString8& a, String8 between, const AutoString8& b, String8 after) {
        return AutoString8(format_before) + a + between + b + after;
    }
}

TEST_CASE("A key longer than the storage holds is rejected instead of stored", "[cql][engine][key_size]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (a text, b text, v text, PRIMARY KEY (a, b));");

    AutoString8 small = AutoString8('x', 100);
    AutoString8 large = AutoString8('y', 5000);

    SECTION("partition and clustering keys") {
        CHECK(starts_with(failure_of(d, statement("INSERT INTO ks.t (a, b) VALUES ('", large, "', '", small, "');")).message, "Key length of "));
        CHECK(starts_with(failure_of(d, statement("INSERT INTO ks.t (a, b) VALUES ('", small, "', '", large, "');")).message, "Key length of "));
        CHECK(starts_with(failure_of(d, statement("UPDATE ks.t SET v = 'v' WHERE a = '", small, "' AND b = '", large, "';")).message, "Key length of "));
        exec(d, statement("INSERT INTO ks.t (a, b) VALUES ('", small, "', '", small, "');"));
        CHECK(select(d, "SELECT a FROM ks.t;").rows.length == 1);
    }

    SECTION("index entries, written or backfilled") {
        AutoString8 medium = AutoString8('z', 300);
        exec(d, statement("INSERT INTO ks.t (a, b, v) VALUES ('", small, "', '", small, "', 'short');"));
        exec(d, statement("INSERT INTO ks.t (a, b, v) VALUES ('", small, "', 'c', '", medium, "');"));
        CHECK(starts_with(failure_of(d, "CREATE INDEX ON ks.t (v);").message, "Cannot index value of size"));
        CHECK(select(d, "SELECT a FROM ks.t;").rows.length == 2);

        exec(d, statement("DELETE FROM ks.t WHERE a = '", small, "' AND b = '", AutoString8("c"), "';"));
        exec(d, "CREATE INDEX ON ks.t (v);");
        CHECK(starts_with(failure_of(d, statement("INSERT INTO ks.t (a, b, v) VALUES ('", small, "', 'c', '", medium, "');")).message, "Cannot index value of size"));
        CHECK(select(d, "SELECT a FROM ks.t WHERE v = 'short';").rows.length == 1);
    }
}
