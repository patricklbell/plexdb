#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.engine;
import cql.language;
import cql.prepared;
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

TEST_CASE("arithmetic runs in a selection", "[cql.engine][selection][arithmetic]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, a tinyint, i int, l bigint, v varint, f float, d double, e decimal, m map<text, int>, x text, n int);");
    exec(d, "INSERT INTO ks.t (k, a, i, l, v, f, d, e, m, x) VALUES (1, 100, 2147483647, 5, 12345678901234567890, 1.5, 2.25, 10.50, {'a': 4}, 'x');");

    SECTION("operators have the usual precedence") {
        CHECK(select_text(d, "SELECT k + 2 * 3, (k + 2) * 3, 7 - 2 - 1, 7 / 2, 7 % 4, -k, -(k + 1) FROM ks.t;") == "7, 9, 4, 3, 3, -1, -2");
    }

    SECTION("numbers widen to the larger operand and integers wrap") {
        CHECK(select_text(d, "SELECT CAST(a + a AS text), a + 1, i + 1, i + l, CAST(v * v AS text) FROM ks.t;") == "-56, 101, -2147483648, 2147483652, 152415787532388367501905199875019052100");
        CHECK(select_text(d, "SELECT CAST(f + 1 AS text), CAST(d / 2 AS text), CAST(e / 7 AS text), CAST(e % 3 AS text), CAST(v + f AS text) FROM ks.t;") == "2.5, 1.125, 1.5, 1.50, 12345678901234567891.5");
        CHECK(select_text(d, "SELECT i + (bigint)1, CAST(i AS bigint) + 1 FROM ks.t;") == "2147483648, 2147483648");
    }

    SECTION("operands are any selector") {
        CHECK(select_text(d, "SELECT m['a'] * 2, sum(k) + count(*), sum(k + 1), blobAsInt(intAsBlob(k)) + 1, (k, k + 1) FROM ks.t;") == "8, 2, 2, 2, (1, 2)");
        CHECK(select_text(d, "SELECT x + 'y', n + 1, k / n FROM ks.t;") == "xy, null, null");
    }

    SECTION("columns are named by their expression") {
        CHECK(column_names(select(d, "SELECT k+1, (k+1)*2, -(k), sum(k)-1, k + -1, (int)1+k, k+1 AS next FROM ks.t;")) == "k + 1, (k + 1) * 2, -(k), system.sum(k) - 1, k + -1, (int)1 + k, next");
        CHECK(select_text(d, "SELECT JSON k + 1 FROM ks.t;") == "{\"k + 1\": 2}");
    }

    SECTION("a division of integers by zero fails the request") {
        engine::Failure failure = failure_of(d, "SELECT i / 0 FROM ks.t;");
        CHECK(failure.kind == engine::FailureKind::FunctionFailure);
        CHECK(failure.message == "the operation 'int / int' failed: / by zero");
        CHECK(failure_of(d, "SELECT e % 0 FROM ks.t;").message == "the operation 'decimal % int' failed: BigInteger divide by zero");
        CHECK(select_text(d, "SELECT CAST(d / 0 AS text) FROM ks.t;") == "Infinity");
    }

    SECTION("operands without a common operator are rejected") {
        CHECK(failure_of(d, "SELECT x - 'y' FROM ks.t;").message == "the '-' operation is not supported between x and 'y'");
        CHECK(failure_of(d, "SELECT x / -Infinity FROM ks.t;").message == "the '/' operation is not supported between x and -Infinity");
        CHECK(failure_of(d, "SELECT m + 1 FROM ks.t;").message == "the '+' operation is not supported between m and 1");
        CHECK(failure_of(d, "SELECT k + null FROM ks.t;").message == "Ambiguous '+' operation with args k and NULL: use type hint to disambiguate, example '(int) ?'");
        CHECK(failure_of(d, "SELECT (k) FROM ks.t;").message == "Cannot infer type for term (k) in selection clause (try using a cast to force a type)");
    }
}

TEST_CASE("a hint confirms the type of an expression", "[cql.engine][selection][hint]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, i int, x text, l frozen<list<int>>, id timeuuid);");
    exec(d, "INSERT INTO ks.t (k, i, x, l) VALUES (1, 7, 'x', [1, 2]);");

    CHECK(select_text(d, "SELECT (int)i, (int)(i + k) * 2, -(int)i, (int)-i, (int)(int)i, (text)x + x FROM ks.t;") == "7, 16, -7, -7, 7, xx");
    CHECK(column_names(select(d, "SELECT (int)(i + k) * 2, (int)max(i), (uuid)id FROM ks.t;")) == "(int)(i + k) * 2, (int)system.max(i), (uuid)id");
    CHECK(select_text(d, "SELECT (frozen<list<int>>)l FROM ks.t;") == "[1, 2]");
    CHECK(select_text(d, "SELECT CAST((varint)i AS text) FROM ks.t;") == "7");

    SECTION("it does not convert") {
        CHECK(failure_of(d, "SELECT (bigint)i FROM ks.t;").message == "Cannot assign value (bigint)i to (bigint)i of type bigint");
        CHECK(failure_of(d, "SELECT (bigint)(1 + 2) FROM ks.t;").message == "Cannot assign value (bigint)(1 + 2) to (bigint)(1 + 2) of type bigint");
        CHECK(failure_of(d, "SELECT (ascii)x FROM ks.t;").message == "Cannot assign value (ascii)x to (ascii)x of type ascii");
    }

    SECTION("a parenthesized column before a minus is not one") {
        CHECK(select_text(d, "SELECT (i)-1, (i) - k FROM ks.t;") == "6, 6");
    }

    SECTION("a parenthesized value before a keyword is not one") {
        exec(d, "CREATE TABLE ks.b (k int, f boolean, PRIMARY KEY (k, f));");
        exec(d, "INSERT INTO ks.b (k, f) VALUES (1, true);");
        CHECK(select_text(d, "SELECT k FROM ks.b WHERE f = (true) AND k = 1;") == "1");
        CHECK(select_text(d, "SELECT k FROM ks.b WHERE k = 1 AND f = (true) LIMIT 1;") == "1");
        CHECK(select_text(d, "SELECT k FROM ks.b WHERE k = 1 AND f = (true) ORDER BY f;") == "1");
    }
}

TEST_CASE("a hinted marker is an operand", "[cql.engine][selection][arithmetic]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY);");
    exec(d, "INSERT INTO ks.t (k) VALUES (1);");

    prepared::ParseResult parsed = prepared::parse(d.database, "SELECT k + (int)?, -(int)? FROM ks.t;", "");
    REQUIRE(type_matches_tag<prepared::ParsedStatement>(parsed));
    auto& prepared = get<prepared::ParsedStatement>(parsed);
    REQUIRE(prepared.bind_variables.length == 2);
    CHECK(prepared.bind_variables[0].type == type::create_basic(type::Basic::int_));

    DynamicArray<Term> values;
    push_back(values, Term{.value = Literal{S64(4)}});
    push_back(values, Term{.value = Literal{S64(5)}});
    REQUIRE(!prepared::bind(prepared.statement, values));

    CollectedRows           rows;
    engine::ExecutionResult result = coroutine::run(engine::execute(d.database, prepared.statement, "", collect_rows(rows)));
    REQUIRE(succeeded(result));
    CHECK(rows.rows[0] == "5, -5");
    // the name does not depend on the value
    CHECK(column_names(rows) == "k + (int)?, -(int)?");

    prepared::ParseResult untyped = prepared::parse(d.database, "SELECT k + ? FROM ks.t;", "");
    CHECK(type_matches_tag<engine::Failure>(untyped));
}

TEST_CASE("a duration moves a date or a timestamp", "[cql.engine][selection][arithmetic]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, d date, ts timestamp);");
    exec(d, "INSERT INTO ks.t (k, d, ts) VALUES (1, '2024-01-31', '2024-01-31 12:00:00+00');");
    CHECK(select_text(d, "SELECT CAST(d + 1d AS text), CAST(d + 1mo AS text), CAST(d - 1mo1d AS text) FROM ks.t;") == "2024-02-01, 2024-02-29, 2023-12-30");
    CHECK(select_text(d, "SELECT CAST(ts + 1mo2d3h AS text), CAST(ts - 1h AS text) FROM ks.t;") == "2024-03-02T15:00:00.000Z, 2024-01-31T11:00:00.000Z");
    CHECK(failure_of(d, "SELECT d + 1h FROM ks.t;").message == "the operation 'date + duration' failed: The duration must have a day precision. Was: 1h");
    CHECK(failure_of(d, "SELECT 1d + d FROM ks.t;").message == "the '+' operation is not supported between 1d and d");
    CHECK(contains(failure_of(d, "SELECT ts - ts FROM ks.t;").message, "Ambiguous '-' operation with args ts and ts"));
}
