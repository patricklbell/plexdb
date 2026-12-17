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
    AutoString8 rows_of(Database& d, String8 cql) {
        CollectedRows rows = select(d, cql);
        AutoString8   out{""};
        String8       separator = "";
        for (const auto& row : rows.rows) {
            out       = out + separator + row;
            separator = " | ";
        }
        return out;
    }

    AutoString8 failure_of(Database& d, String8 cql) {
        engine::ExecutionResult result = run(d, cql, discard_rows());
        REQUIRE(type_matches_tag<engine::Failure>(result));
        return AutoString8(get<engine::Failure>(result).message);
    }

    void create(Database& d) {
        exec(d, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};");
        exec(d, "CREATE TABLE ks.t (k int, c int, v int, PRIMARY KEY (k, c));");
    }
}

TEST_CASE("An empty value of a fixed-width type is a value, not null", "[cql][engine][empty_values]") {
    Database d;
    create(d);
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES (1, 1, blobAsInt(0x));");
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES (1, 2, 5);");

    CHECK(rows_of(d, "SELECT intAsBlob(v) FROM ks.t WHERE k = 1 AND c = 1;") == "0x");
    CHECK(rows_of(d, "SELECT JSON v FROM ks.t WHERE k = 1 AND c = 1;") == "{\"v\": \"\"}");
    CHECK(rows_of(d, "SELECT c FROM ks.t WHERE v = blobAsInt(0x) ALLOW FILTERING;") == "1");

    SECTION("it orders before every other value and aggregates as no value") {
        CHECK(rows_of(d, "SELECT c FROM ks.t WHERE v < 0 ALLOW FILTERING;") == "1");
        CHECK(rows_of(d, "SELECT count(v), max(v), sum(v) FROM ks.t;") == "2, 5, 5");
    }

    SECTION("an empty JSON string is an empty value") {
        exec(d, "INSERT INTO ks.t JSON '{\"k\": 2, \"c\": 1, \"v\": \"\"}';");
        CHECK(rows_of(d, "SELECT intAsBlob(v) FROM ks.t WHERE k = 2;") == "0x");
    }

    SECTION("a secondary index skips it, so its lookup scans") {
        exec(d, "CREATE INDEX ON ks.t (v);");
        CHECK(rows_of(d, "SELECT c FROM ks.t WHERE v = blobAsInt(0x);") == "1");
        CHECK(rows_of(d, "SELECT c FROM ks.t WHERE v = 5;") == "2");
    }

    SECTION("a key column takes no empty value") {
        CHECK(failure_of(d, "INSERT INTO ks.t (k, c, v) VALUES (blobAsInt(0x), 1, 1);") == String8("Key may not be empty"));
        CHECK(failure_of(d, "INSERT INTO ks.t (k, c, v) VALUES (1, blobAsInt(0x), 1);") == String8("Invalid empty value for clustering column c"));
    }
}
