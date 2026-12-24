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
    void create(Database& d, String8 table) {
        create_keyspace(d);
        exec(d, table);
    }
}

TEST_CASE("aggregates fold the selected rows into one", "[cql.engine][selection]") {
    Database d;
    create(d, "CREATE TABLE ks.t (a int, b int, c double, d decimal, primary key (a, b));");

    SECTION("an empty table gives one row of empty aggregates") {
        CHECK(select_text(d, "SELECT count(*), count(b), max(b), sum(b), avg(b) FROM ks.t;") == "0, 0, null, 0, 0");
        CHECK(column_names(select(d, "SELECT count(*), max(b), b FROM ks.t;")) == "count, system.max(b), b");
    }

    SECTION("aggregates skip nulls and take other columns from the first row") {
        exec(d, "INSERT INTO ks.t (a, b, c, d) VALUES (1, 1, 11.5, 11.5);");
        exec(d, "INSERT INTO ks.t (a, b, c, d) VALUES (1, 2, 9.5, 1.5);");
        exec(d, "INSERT INTO ks.t (a, b, c, d) VALUES (1, 3, 9.0, 2.0);");
        exec(d, "INSERT INTO ks.t (a, b) VALUES (1, 5);");
        CHECK(select_text(d, "SELECT count(*), count(1), count(c), min(b), max(b), sum(b), avg(b), b FROM ks.t;") == "4, 4, 3, 1, 5, 11, 2, 1");
        CHECK(select_text(d, "SELECT CAST(sum(d) AS text), CAST(avg(d) AS text) FROM ks.t;") == "15.0, 5.0");
        CHECK(select_text(d, "SELECT count(*) FROM ks.t LIMIT 1;") == "4");
    }

    SECTION("an aggregate of an aggregate is rejected") {
        CHECK(contains(failure_of(d, "SELECT max(sum(b)) FROM ks.t;").message, "aggregate functions cannot be used as arguments of aggregate functions"));
    }
}

TEST_CASE("GROUP BY aggregates each group of a primary key prefix", "[cql.engine][selection]") {
    Database d;
    create(d, "CREATE TABLE ks.t (a int, b int, c int, v int, primary key (a, b, c));");
    exec(d, "INSERT INTO ks.t (a, b, c, v) VALUES (1, 1, 1, 10);");
    exec(d, "INSERT INTO ks.t (a, b, c, v) VALUES (1, 1, 2, 20);");
    exec(d, "INSERT INTO ks.t (a, b, c, v) VALUES (1, 2, 1, 30);");

    CHECK(select_text(d, "SELECT b, count(*), sum(v) FROM ks.t WHERE a = 1 GROUP BY b;") == "1, 2, 30 | 2, 1, 30");
    CHECK(select_text(d, "SELECT b, count(*) FROM ks.t WHERE a = 1 GROUP BY b LIMIT 1;") == "1, 2");
    CHECK(select_text(d, "SELECT b, c FROM ks.t WHERE a = 1 GROUP BY b;") == "1, 1 | 2, 1");
    CHECK(select_text(d, "SELECT b, c FROM ks.t PER PARTITION LIMIT 2;") == "1, 1 | 1, 2");
    CHECK(select_text(d, "SELECT count(*) FROM ks.t WHERE a = 7 GROUP BY b;") == "");

    CHECK(contains(failure_of(d, "SELECT count(*) FROM ks.t GROUP BY v;").message, "only supported on the columns of the PRIMARY KEY"));
    CHECK(contains(failure_of(d, "SELECT count(*) FROM ks.t WHERE a = 1 GROUP BY c;").message, "following their declared order"));
    CHECK(contains(failure_of(d, "SELECT count(*) FROM ks.t GROUP BY b;").message, "following their declared order"));
}

TEST_CASE("selectors reach into casts, fields, elements and nested calls", "[cql.engine][selection]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TYPE ks.point (x int, y int);");
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, p frozen<point>, m map<text, int>, s set<int>, f float, ts timestamp);");
    exec(d, "INSERT INTO ks.t (k, p, m, s, f, ts) VALUES (1, {x: 3, y: 4}, {'a': 1, 'b': 2, 'c': 3}, {1, 5, 9}, 5.2, '2015-05-21 11:03:02+00');");

    CHECK(select_text(d, "SELECT p.x, p.y FROM ks.t;") == "3, 4");
    CHECK(select_text(d, "SELECT m['b'], m['z'], s[5], s[6] FROM ks.t;") == "2, null, 5, null");
    CHECK(select_text(d, "SELECT m['c'..], m['b'..'b'], s[..5] FROM ks.t;") == "{c: 3}, {b: 2}, {1, 5}");
    CHECK(select_text(d, "SELECT CAST(f AS text), CAST(f AS int), CAST(ts AS text), CAST(CAST(ts AS date) AS text) FROM ks.t;") == "5.2, 5, 2015-05-21T11:03:02.000Z, 2015-05-21");
    CHECK(column_names(select(d, "SELECT CAST(k AS int), CAST(k AS text), p.x, to_unix_timestamp(ts) FROM ks.t;")) == "k, cast(k as text), p.x, system.to_unix_timestamp(ts)");
    CHECK(select_text(d, "SELECT to_unix_timestamp(max(ts)), blobAsInt(intAsBlob(k)) FROM ks.t;") == "1432206182000, 1");

    CHECK(contains(failure_of(d, "SELECT CAST(p AS int) FROM ks.t;").message, "cannot be cast to"));
    CHECK(contains(failure_of(d, "SELECT k.x FROM ks.t;").message, "is not a user type"));
    CHECK(contains(failure_of(d, "SELECT nofunction(k) FROM ks.t;").message, "Unknown function"));
    CHECK(contains(failure_of(d, "SELECT blobAsInt(k) FROM ks.t;").message, "cannot be passed as argument 0"));
    CHECK(contains(failure_of(d, "SELECT blobAsInt(0x0001) FROM ks.t;").message, "is not a valid binary representation for type int"));
}

TEST_CASE("a function in a value takes and gives typed values", "[cql.engine][selection]") {
    Database d;
    create(d, "CREATE TABLE ks.t (k int PRIMARY KEY, d date, n bigint, u uuid, v varint);");

    exec(d, "INSERT INTO ks.t (k, d, n, u, v) VALUES (1, to_date(86400000), toUnixTimestamp(max_timeuuid('2011-02-03 04:05:00+0000')), now(), toTimestamp(min_timeuuid(5)));");
    CHECK(select_text(d, "SELECT CAST(d AS text), n, CAST(v AS text) FROM ks.t;") == "1970-01-02, 1296705900000, 5");
    // @note the receiver's type is checked when the statement is prepared, so the engine only
    // refuses a value it cannot write
    CHECK(failure_of(d, "INSERT INTO ks.t (k, n) VALUES (2, currentDate());").message.length > 0);
}

TEST_CASE("SELECT JSON DISTINCT returns each partition once", "[cql.engine][selection]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int, c int, PRIMARY KEY (k, c));");
    exec(d, "INSERT INTO ks.t (k, c) VALUES (0, 1);");
    exec(d, "INSERT INTO ks.t (k, c) VALUES (0, 2);");
    auto rows = select(d, "SELECT JSON DISTINCT k FROM ks.t;");
    REQUIRE(rows.rows.length == 1);
    CHECK(rows.rows[0] == "{\"k\": 0}");
}

TEST_CASE("a constant is selected only with a type", "[cql.engine][selection]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY);");
    exec(d, "INSERT INTO ks.t (k) VALUES (0);");
    CHECK(failure_of(d, "SELECT 5 FROM ks.t;").message == "Cannot infer type for term 5 in selection clause (try using a cast to force a type)");
    CHECK(column_names(select(d, "SELECT (int)5 FROM ks.t;")) == "(int)5");
    CHECK(select_text(d, "SELECT count(5) FROM ks.t;") == "1");
}
