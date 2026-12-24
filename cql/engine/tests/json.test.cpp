#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.tagged_union;

import cql.engine;
import cql.test.engine_helpers;

using namespace plexdb;
using namespace cql;
using namespace cql::test;

TEST_CASE("JSON values round-trip through INSERT JSON and SELECT JSON", "[cql][engine][json]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TYPE ks.p (a int, \"Foo\" text);");
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, \"Mixed\" int, l list<int>, m map<int, boolean>, u frozen<p>, ts timestamp, i inet, b blob, du duration);");

    exec(d, "INSERT INTO ks.t JSON '{\"k\": 0, \"\\\"Mixed\\\"\": 1, \"l\": [3, 1], \"m\": {\"2\": true}, \"u\": {\"A\": 5, \"\\\"Foo\\\"\": \"x\"}, \"ts\": 0, \"i\": \"::1\", \"b\": \"0x0f\", \"du\": \"6h40m\"}';");
    CHECK(select_text(d, "SELECT JSON k, \"Mixed\", l, m, u FROM ks.t;") == "{\"k\": 0, \"\\\"Mixed\\\"\": 1, \"l\": [3, 1], \"m\": {\"2\": true}, \"u\": {\"a\": 5, \"\\\"Foo\\\"\": \"x\"}}");
    CHECK(select_text(d, "SELECT JSON ts, i, b, du FROM ks.t;") == "{\"ts\": \"1970-01-01 00:00:00.000Z\", \"i\": \"0:0:0:0:0:0:0:1\", \"b\": \"0x0f\", \"du\": \"6h40m\"}");

    SECTION("missing columns default to null, or are left alone with DEFAULT UNSET") {
        exec(d, "INSERT INTO ks.t JSON '{\"k\": 0}' DEFAULT UNSET;");
        CHECK(select_text(d, "SELECT \"Mixed\" FROM ks.t;") == "1");
        exec(d, "INSERT INTO ks.t JSON '{\"k\": 0}';");
        CHECK(select_text(d, "SELECT \"Mixed\", l FROM ks.t;") == "null, null");
    }

    SECTION("invalid objects are rejected") {
        CHECK(contains(failure_of(d, "INSERT INTO ks.t JSON '{\"k\": 0, \"zzz\": 1}';").message, "JSON values map contains unrecognized column"));
        CHECK(contains(failure_of(d, "INSERT INTO ks.t JSON '{\"k\": 0, \"\\\"Mixed\\\"\": \"x\"}';").message, "Unable to make int from 'x'"));
        CHECK(contains(failure_of(d, "INSERT INTO ks.t JSON '[1]';").message, "Could not decode JSON string as a map"));
        CHECK(failure_of(d, "INSERT INTO ks.t JSON 'null';").message == "Got null for INSERT JSON values");
    }

    SECTION("toJson and fromJson outside the selection") {
        exec(d, "CREATE TABLE ks.s (k int PRIMARY KEY, v text, t time);");
        exec(d, "INSERT INTO ks.s (k, v, t) VALUES (fromJson('3'), toJson(-12), fromJson('\"07:35:07.000111222\"'));");
        CHECK(select_text(d, "SELECT k, v, toJson(t) FROM ks.s;") == "3, -12, \"07:35:07.000111222\"");
        CHECK(failure_of(d, "SELECT fromJson(v) FROM ks.s;").message == "fromJson() cannot be used in the selection clause of a SELECT statement");
    }

    SECTION("NaN and infinities are null") {
        exec(d, "CREATE TABLE ks.f (k int PRIMARY KEY, x double);");
        exec(d, "INSERT INTO ks.f (k, x) VALUES (0, NaN);");
        CHECK(select_text(d, "SELECT JSON x FROM ks.f;") == "{\"x\": null}");
    }
}

TEST_CASE("An empty non-frozen collection is stored as null", "[cql][engine][json]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, l list<int>, fl frozen<list<int>>);");
    exec(d, "INSERT INTO ks.t (k, l, fl) VALUES (0, [1], [1]);");
    exec(d, "INSERT INTO ks.t (k, l, fl) VALUES (0, [], []);");
    CHECK(select_text(d, "SELECT l, fl FROM ks.t;") == "null, []");
}
