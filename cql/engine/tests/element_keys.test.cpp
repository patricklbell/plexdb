#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.tagged_union;

import cql.engine;
import cql.test.engine_helpers;

using namespace plexdb;
using namespace cql;
using namespace cql::test;

// @note a decimal prints as its unscaled value in hex, then its scale: 1.00 is 0x64e-2
TEST_CASE("equal decimals of different scales are one element", "[cql.engine][collections]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, s set<decimal>, m map<decimal, int>, n set<frozen<set<decimal>>>, f frozen<map<decimal, int>>);");

    SECTION("in one literal, the first key and the last value") {
        exec(d, "INSERT INTO ks.t (k, s, m, f) VALUES (0, {1.00, 1.0, 1}, {2.0: 9, 2.00: 5}, {2.0: 9, 2.00: 5});");
        CHECK(select_text(d, "SELECT s, m, f FROM ks.t;") == "{0x64e-2}, {0x14e-1: 5}, {0x14e-1: 5}");
    }
    SECTION("written, overwritten and removed") {
        exec(d, "UPDATE ks.t USING TIMESTAMP 1 SET s = s + {10.0, 9}, m[1.0] = 1, m[0.5] = 7 WHERE k = 0;");
        exec(d, "UPDATE ks.t USING TIMESTAMP 2 SET s = s + {1E+1}, m[1.00] = 2 WHERE k = 0;");
        CHECK(select_text(d, "SELECT s, m FROM ks.t;") == "{0x09e-0, 0x01e--1}, {0x05e-1: 7, 0x64e-2: 2}");
        CHECK(select_text(d, "SELECT m[1] FROM ks.t;") == "2");
        exec(d, "DELETE m[1.000] FROM ks.t USING TIMESTAMP 3 WHERE k = 0;");
        exec(d, "UPDATE ks.t USING TIMESTAMP 3 SET s = s - {9.00} WHERE k = 0;");
        CHECK(select_text(d, "SELECT s, m FROM ks.t;") == "{0x01e--1}, {0x05e-1: 7}");
    }
    SECTION("inside a frozen element") {
        exec(d, "UPDATE ks.t USING TIMESTAMP 1 SET n = n + {{1.0, 2}} WHERE k = 0;");
        exec(d, "UPDATE ks.t USING TIMESTAMP 2 SET n = n + {{2.0, 1}} WHERE k = 0;");
        CHECK(select_text(d, "SELECT n FROM ks.t;") == "{{0x01e-0, 0x14e-1}}");
    }
    SECTION("in a condition") {
        exec(d, "INSERT INTO ks.t (k, s, m) VALUES (0, {1.0}, {1.0: 5});");
        exec(d, "UPDATE ks.t SET f = {1: 1} WHERE k = 0 IF m[1.00] = 5 AND s CONTAINS 1.000 AND m CONTAINS KEY 1;");
        CHECK(select_text(d, "SELECT f FROM ks.t;") == "{0x01e-0: 1}");
    }
}
