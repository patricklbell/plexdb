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

    bool contains(const AutoString8& haystack, String8 needle) {
        for (U64 i = 0; i + needle.length <= haystack.length; i++) {
            if (String8(haystack.c_str + i, needle.length) == needle) {
                return true;
            }
        }
        return false;
    }

    void create(Database& d) {
        exec(d, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};");
    }
}

TEST_CASE("JSON values round-trip through INSERT JSON and SELECT JSON", "[cql][engine][json]") {
    Database d;
    create(d);
    exec(d, "CREATE TYPE ks.p (a int, \"Foo\" text);");
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, \"Mixed\" int, l list<int>, m map<int, boolean>, u frozen<p>, ts timestamp, i inet, b blob, du duration);");

    exec(d, "INSERT INTO ks.t JSON '{\"k\": 0, \"\\\"Mixed\\\"\": 1, \"l\": [3, 1], \"m\": {\"2\": true}, \"u\": {\"A\": 5, \"\\\"Foo\\\"\": \"x\"}, \"ts\": 0, \"i\": \"::1\", \"b\": \"0x0f\", \"du\": \"6h40m\"}';");
    CHECK(rows_of(d, "SELECT JSON k, \"Mixed\", l, m, u FROM ks.t;") == "{\"k\": 0, \"\\\"Mixed\\\"\": 1, \"l\": [3, 1], \"m\": {\"2\": true}, \"u\": {\"a\": 5, \"\\\"Foo\\\"\": \"x\"}}");
    CHECK(rows_of(d, "SELECT JSON ts, i, b, du FROM ks.t;") == "{\"ts\": \"1970-01-01 00:00:00.000Z\", \"i\": \"0:0:0:0:0:0:0:1\", \"b\": \"0x0f\", \"du\": \"6h40m\"}");

    SECTION("missing columns default to null, or are left alone with DEFAULT UNSET") {
        exec(d, "INSERT INTO ks.t JSON '{\"k\": 0}' DEFAULT UNSET;");
        CHECK(rows_of(d, "SELECT \"Mixed\" FROM ks.t;") == "1");
        exec(d, "INSERT INTO ks.t JSON '{\"k\": 0}';");
        CHECK(rows_of(d, "SELECT \"Mixed\", l FROM ks.t;") == "null, null");
    }

    SECTION("invalid objects are rejected") {
        CHECK(contains(failure_of(d, "INSERT INTO ks.t JSON '{\"k\": 0, \"zzz\": 1}';"), "JSON values map contains unrecognized column"));
        CHECK(contains(failure_of(d, "INSERT INTO ks.t JSON '{\"k\": 0, \"\\\"Mixed\\\"\": \"x\"}';"), "Unable to make int from 'x'"));
        CHECK(contains(failure_of(d, "INSERT INTO ks.t JSON '[1]';"), "Could not decode JSON string as a map"));
        CHECK(failure_of(d, "INSERT INTO ks.t JSON 'null';") == String8("Got null for INSERT JSON values"));
    }

    SECTION("toJson and fromJson outside the selection") {
        exec(d, "CREATE TABLE ks.s (k int PRIMARY KEY, v text, t time);");
        exec(d, "INSERT INTO ks.s (k, v, t) VALUES (fromJson('3'), toJson(-12), fromJson('\"07:35:07.000111222\"'));");
        CHECK(rows_of(d, "SELECT k, v, toJson(t) FROM ks.s;") == "3, -12, \"07:35:07.000111222\"");
        CHECK(failure_of(d, "SELECT fromJson(v) FROM ks.s;") == String8("fromJson() cannot be used in the selection clause of a SELECT statement"));
    }

    SECTION("NaN and infinities are null") {
        exec(d, "CREATE TABLE ks.f (k int PRIMARY KEY, x double);");
        exec(d, "INSERT INTO ks.f (k, x) VALUES (0, NaN);");
        CHECK(rows_of(d, "SELECT JSON x FROM ks.f;") == "{\"x\": null}");
    }
}

TEST_CASE("An empty non-frozen collection is stored as null", "[cql][engine][json]") {
    Database d;
    create(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, l list<int>, fl frozen<list<int>>);");
    exec(d, "INSERT INTO ks.t (k, l, fl) VALUES (0, [1], [1]);");
    exec(d, "INSERT INTO ks.t (k, l, fl) VALUES (0, [], []);");
    CHECK(rows_of(d, "SELECT l, fl FROM ks.t;") == "null, []");
}
