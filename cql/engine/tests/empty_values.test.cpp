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
    void create(Database& d) {
        create_keyspace(d);
        exec(d, "CREATE TABLE ks.t (k int, c int, v int, PRIMARY KEY (k, c));");
    }
}

TEST_CASE("An empty value of a fixed-width type is a value, not null", "[cql][engine][empty_values]") {
    Database d;
    create(d);
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES (1, 1, blobAsInt(0x));");
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES (1, 2, 5);");

    CHECK(select_text(d, "SELECT intAsBlob(v) FROM ks.t WHERE k = 1 AND c = 1;") == "0x");
    CHECK(select_text(d, "SELECT JSON v FROM ks.t WHERE k = 1 AND c = 1;") == "{\"v\": \"\"}");
    CHECK(select_text(d, "SELECT c FROM ks.t WHERE v = blobAsInt(0x) ALLOW FILTERING;") == "1");

    SECTION("it orders before every other value and aggregates as no value") {
        CHECK(select_text(d, "SELECT c FROM ks.t WHERE v < 0 ALLOW FILTERING;") == "1");
        CHECK(select_text(d, "SELECT count(v), max(v), sum(v) FROM ks.t;") == "2, 5, 5");
    }

    SECTION("an empty JSON string is an empty value") {
        exec(d, "INSERT INTO ks.t JSON '{\"k\": 2, \"c\": 1, \"v\": \"\"}';");
        CHECK(select_text(d, "SELECT intAsBlob(v) FROM ks.t WHERE k = 2;") == "0x");
    }

    SECTION("a secondary index skips it, so its lookup scans") {
        exec(d, "CREATE INDEX ON ks.t (v);");
        CHECK(select_text(d, "SELECT c FROM ks.t WHERE v = blobAsInt(0x);") == "1");
        CHECK(select_text(d, "SELECT c FROM ks.t WHERE v = 5;") == "2");
    }

    SECTION("a key column takes no empty value") {
        CHECK(failure_of(d, "INSERT INTO ks.t (k, c, v) VALUES (blobAsInt(0x), 1, 1);").message == "Key may not be empty");
        CHECK(failure_of(d, "INSERT INTO ks.t (k, c, v) VALUES (1, blobAsInt(0x), 1);").message == "Invalid empty value for clustering column c");
    }
}
