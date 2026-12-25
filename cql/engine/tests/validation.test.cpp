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
    constexpr const char* REQUIRES_FILTERING = "Cannot execute this query as it might involve data filtering and thus may have unpredictable performance. If you want to execute this query despite the performance unpredictability, use ALLOW FILTERING";

}

TEST_CASE("partitions named by IN are returned in the order of their key values", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int, c int, PRIMARY KEY (k, c));");
    for (S32 k = 0; k < 6; k++) {
        exec(d, AutoString8("INSERT INTO ks.t (k, c) VALUES (") + plexdb::to_str(S64(k)) + ", 0);");
    }
    CHECK(select_text(d, "SELECT k FROM ks.t WHERE k IN (5, 1, 3, 0);") == "0 | 1 | 3 | 5");
}

TEST_CASE("token() must name every partition key column in order", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (a int, b int, c int, PRIMARY KEY ((a, b), c));");
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE token(a, e) = token(0, 0);").message == "Undefined column name e");
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE token(a, c) = token(0, 0);").message == "The token() function is only supported on the partition key, found on c");
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE token(b, a) = token(0, 0);").message == "The token function arguments must be in the partition key order: a, b");
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE token(a) = token(0);").message == "The token() function must be applied to all partition key components or none of them");
}

TEST_CASE("PER PARTITION LIMIT is rejected where it has no meaning", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int, c int, PRIMARY KEY (k, c));");
    CHECK(failure_of(d, "SELECT DISTINCT k FROM ks.t PER PARTITION LIMIT 2;").message == "PER PARTITION LIMIT is not allowed with SELECT DISTINCT queries");
    CHECK(failure_of(d, "SELECT count(*) FROM ks.t PER PARTITION LIMIT 2;").message == "PER PARTITION LIMIT is not allowed with aggregate queries.");
}

TEST_CASE("element updates of a frozen collection are rejected", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, l frozen<list<int>>, m frozen<map<int, int>>);");
    CHECK(failure_of(d, "DELETE l[0] FROM ks.t WHERE k = 0;").message == "Invalid deletion operation for frozen collection column l");
    CHECK(failure_of(d, "DELETE m[0] FROM ks.t WHERE k = 0;").message == "Invalid deletion operation for frozen collection column m");
}

TEST_CASE("a function that fails in a write fails the write", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int);");
    run(d, "INSERT INTO ks.t (k, v) VALUES (0, blobAsInt(0x01));", discard_rows());
    run(d, "UPDATE ks.t SET v = blobAsInt(0x01) WHERE k = 1;", discard_rows());
    CHECK(select_text(d, "SELECT k FROM ks.t;") == "");
}

TEST_CASE("aggregates over infinity stay infinite", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v double);");
    exec(d, "INSERT INTO ks.t (k, v) VALUES (0, Infinity);");
    exec(d, "INSERT INTO ks.t (k, v) VALUES (1, 1.0);");
    CHECK(select_text(d, "SELECT sum(v), avg(v) FROM ks.t;") == "Inf, Inf");
}

TEST_CASE("a collection literal may not hold null", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, l list<int>);");
    CHECK(failure_of(d, "INSERT INTO ks.t (k, l) VALUES (0, [1, null]);").message == "null is not supported inside collections");
}

TEST_CASE("one index answers a query across partitions; other restrictions filter", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int, c1 int, c2 int, a text, b text, PRIMARY KEY (k, c1, c2));");
    exec(d, "CREATE INDEX ON ks.t (a);");
    exec(d, "CREATE INDEX ON ks.t (b);");
    exec(d, "CREATE INDEX ON ks.t (c2);");
    exec(d, "INSERT INTO ks.t (k, c1, c2, a, b) VALUES (0, 1, 2, 'x', 'y');");

    SECTION("a clustering restriction with an index on another column filters") {
        CHECK(failure_of(d, "SELECT k FROM ks.t WHERE c1 = 1 AND a = 'x';").message == String8(REQUIRES_FILTERING));
        CHECK(failure_of(d, "SELECT k FROM ks.t WHERE c1 > 0 AND a = 'x';").message == String8(REQUIRES_FILTERING));
        CHECK(select_text(d, "SELECT k FROM ks.t WHERE c1 = 1 AND a = 'x' ALLOW FILTERING;") == "0");
    }

    SECTION("a second indexed column filters") {
        CHECK(failure_of(d, "SELECT k FROM ks.t WHERE a = 'x' AND b = 'y';").message == String8(REQUIRES_FILTERING));
        CHECK(failure_of(d, "SELECT k FROM ks.t WHERE c2 = 2 AND a = 'x';").message == String8(REQUIRES_FILTERING));
        CHECK(failure_of(d, "SELECT k FROM ks.t WHERE a = 'x' AND c2 = 2;").message == String8(REQUIRES_FILTERING));
        CHECK(select_text(d, "SELECT k FROM ks.t WHERE a = 'x' AND b = 'y' ALLOW FILTERING;") == "0");
    }

    SECTION("within one partition a clustering slice uses no index") {
        CHECK(select_text(d, "SELECT k FROM ks.t WHERE k = 0 AND c1 = 1 AND c2 >= 0 AND a = 'x';") == "0");
    }

    SECTION("CONTAINS on a clustering column without an index names the operator") {
        exec(d, "CREATE TABLE ks.f (k int, c frozen<list<int>>, PRIMARY KEY (k, c));");
        CHECK(failure_of(d, "SELECT * FROM ks.f WHERE c CONTAINS 1;").message == "Clustering column restrictions require the use of secondary indices or filtering for map-element restrictions and for the following operators: CONTAINS, CONTAINS KEY, LIKE, ANN");
    }
}

TEST_CASE("a partition holding only static data orders before its rows", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (a int, b int, s int static, PRIMARY KEY (a, b));");
    exec(d, "INSERT INTO ks.t (a, b) VALUES (1, 1);");
    exec(d, "UPDATE ks.t SET s = 3 WHERE a = 3;");
    CHECK(select_text(d, "SELECT a, b FROM ks.t WHERE a IN (1, 3) ORDER BY b ASC;") == "3, null | 1, 1");
    CHECK(select_text(d, "SELECT a, b FROM ks.t WHERE a IN (1, 3) ORDER BY b DESC;") == "1, 1 | 3, null");
}

TEST_CASE("CLUSTERING ORDER names a prefix of the clustering columns in order", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    CHECK(failure_of(d, "CREATE TABLE ks.t (pk int, ck1 int, ck2 int, v int, PRIMARY KEY (pk, ck1, ck2)) WITH CLUSTERING ORDER BY (ck1 ASC, v ASC);").message == "Only clustering key columns can be defined in CLUSTERING ORDER directive: [v] are not clustering columns");
    CHECK(failure_of(d, "CREATE TABLE ks.t (pk int, ck1 int, ck2 int, v int, PRIMARY KEY (pk, ck1, ck2)) WITH CLUSTERING ORDER BY (ck2 ASC, ck1 DESC);").message == "The order of columns in the CLUSTERING ORDER directive must match that of the clustering columns (ck1 must appear before ck2)");
    CHECK(failure_of(d, "CREATE TABLE ks.t (pk int, ck1 int, ck2 int, v int, PRIMARY KEY (pk, ck1, ck2)) WITH CLUSTERING ORDER BY (ck2 ASC);").message == "Missing CLUSTERING ORDER for column ck1");
    exec(d, "CREATE TABLE ks.t (pk int, ck1 int, ck2 int, PRIMARY KEY (pk, ck1, ck2)) WITH CLUSTERING ORDER BY (ck1 DESC);");
}

TEST_CASE("column types that cannot be stored are rejected", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    CHECK(failure_of(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v frozen<text>);").message == "frozen<> is only allowed on collections, tuples, and user-defined types");
    CHECK(failure_of(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v set<set<int>>);").message == "Non-frozen collections are not allowed inside collections: set<set<int>>");
    CHECK(failure_of(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v set<counter>);").message == "Counters are not allowed inside collections");
    CHECK(failure_of(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int) WITH default_time_to_live = -1;").message == "default_time_to_live must be greater than or equal to 0 (got -1)");
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v set<frozen<set<int>>>);");
}

TEST_CASE("a user type in a partition key takes no new fields", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TYPE ks.u (a int);");
    exec(d, "CREATE TABLE ks.p (k frozen<u> PRIMARY KEY, v int);");
    CHECK(failure_of(d, "ALTER TYPE ks.u ADD b int;").message == "Cannot add new field to type ks.u because it is used in the partition key column k of table ks.p");
    exec(d, "DROP TABLE ks.p;");
    exec(d, "CREATE TABLE ks.c (k int, c frozen<u>, PRIMARY KEY (k, c));");
    exec(d, "ALTER TYPE ks.u ADD b int;");
}

TEST_CASE("table definitions are validated as Cassandra validates them", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.counts (k int PRIMARY KEY, c counter);");
    CHECK(failure_of(d, "ALTER TABLE ks.counts ADD t text;").message == "Cannot have a non counter column (\"t\") in a counter table");
    exec(d, "CREATE TABLE ks.plain (k int PRIMARY KEY, t text);");
    CHECK(failure_of(d, "ALTER TABLE ks.plain ADD c counter;").message == "Cannot have a counter column (\"c\") in a non counter table");

    CHECK(failure_of(d, "CREATE TABLE ks.\"d-3\" (k int PRIMARY KEY);").message == "ks.d-3: Table name must not be empty or not contain non-alphanumeric-underscore characters (got \"d-3\")");
    CHECK(failure_of(d, "CREATE TABLE ks.b (k int PRIMARY KEY) WITH bloom_filter_fp_chance = 0.0000001;").message == "bloom_filter_fp_chance must be larger than 6.71e-05 and less than or equal to 1 (got 1e-07)");
    CHECK(failure_of(d, "CREATE TABLE ks.z (k int PRIMARY KEY) WITH compression = {'sstable_compressor': 'DeflateCompressor'};").message == "Unknown compression options (sstable_compressor)");
    CHECK(failure_of(d, "CREATE TABLE ks.v (k int PRIMARY KEY, v vector<float, 0>);").message == "vectors may only have positive dimensions; given 0");
    exec(d, "CREATE TABLE ks.ok (k int PRIMARY KEY) WITH compression = {'class': 'LZ4Compressor', 'chunk_length_in_kb': 16};");
}

TEST_CASE("a value must have the column's type", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, i int, v vector<int, 2>);");
    CHECK(failure_of(d, "INSERT INTO ks.t (k, i) VALUES (0, (bigint) 1);").message == "Cannot assign value of type bigint to column i of type int");
    CHECK(failure_of(d, "INSERT INTO ks.t (k, v) VALUES (0, [(bigint) 1, (bigint) 2]);").message == "Invalid vector literal: value of type bigint is not of type int");
    CHECK(failure_of(d, "INSERT INTO ks.t (k, v) VALUES (0, [1]);").message == "Invalid vector literal for v of type vector<int, 2>");
    CHECK(failure_of(d, "INSERT INTO ks.t (k, v) VALUES (0, 0x);").message == "Invalid HEX constant (0x) for \"v\" of type vector<int, 2>");
}

TEST_CASE("a string constant for a tuple is the tuple's string form", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int, c int, t frozen<tuple<int, text>>, PRIMARY KEY (k, c));");
    exec(d, "INSERT INTO ks.t (k, c, t) VALUES (0, 0, '0:0');");
    exec(d, "INSERT INTO ks.t (k, c, t) VALUES (0, 1, '1');");
    exec(d, "INSERT INTO ks.t (k, c, t) VALUES (0, 2, '1:1\\:1');");
    exec(d, "INSERT INTO ks.t (k, c, t) VALUES (0, 3, '@:1');");
    CHECK(select_text(d, "SELECT t FROM ks.t;") == "(0, 0) | (1, null) | (1, 1:1) | (null, 1)");
    CHECK(failure_of(d, "INSERT INTO ks.t (k, c, t) VALUES (1, 0, '1:2:3');").message == "Invalid tuple literal: too many elements. Type frozen<tuple<int, text>> expects 2 but got 3");
}

TEST_CASE("CONTAINS on a clustering column is checked like other clustering restrictions", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (a int, b int, c frozen<list<int>>, d int, PRIMARY KEY (a, b, c));");
    exec(d, "INSERT INTO ks.t (a, b, c, d) VALUES (21, 22, [2, 3], 24);");
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE b > 20 AND c CONTAINS 2;").message == "Clustering column \"c\" cannot be restricted (preceding column \"b\" is restricted by a non-EQ relation)");
    CHECK(select_text(d, "SELECT d FROM ks.t WHERE b > 20 AND c CONTAINS 2 ALLOW FILTERING;") == "24");
    CHECK(failure_of(d, "DELETE FROM ks.t WHERE a = 21 AND b = 22 AND c CONTAINS 2;").message == "Cannot restrict clustering column c by a CONTAINS relation in a modification statement");
}

TEST_CASE("durations are kept out of keys, sets and map keys", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    CHECK(failure_of(d, "CREATE TABLE ks.t (k int PRIMARY KEY, s set<duration>);").message == "Durations are not allowed inside sets: set<duration>");
    CHECK(failure_of(d, "CREATE TABLE ks.t (s frozen<set<duration>> PRIMARY KEY, v int);").message == "Durations are not allowed inside sets: frozen<set<duration>>");
    CHECK(failure_of(d, "CREATE TABLE ks.t (k int PRIMARY KEY, m map<duration, text>);").message == "Durations are not allowed as map keys: map<duration, text>");
    CHECK(failure_of(d, "CREATE TABLE ks.t (k int, m frozen<map<text, list<tuple<int, duration>>>>, PRIMARY KEY (k, m));").message == "duration type is not supported for PRIMARY KEY column 'm'");
    exec(d, "CREATE TYPE ks.u (a duration);");
    CHECK(failure_of(d, "CREATE TABLE ks.t (k int, u frozen<u>, PRIMARY KEY (k, u));").message == "duration type is not supported for PRIMARY KEY column 'u'");
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, d duration, l list<duration>);");
}

TEST_CASE("a duration literal out of range fails the write", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, d duration);");
    CHECK(failure_of(d, "INSERT INTO ks.t (k, d) VALUES (0, 9223372036854775807d);").message == "Invalid duration. The total number of days must be less or equal to 2147483647");
    CHECK(select_text(d, "SELECT k FROM ks.t;") == "");
}

TEST_CASE("a batch is held to its size limit by the cells it writes", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v text);");
    AutoString8 value(U64(200));
    for (U64 i = 0; i < value.length; i++) {
        value.c_str[i] = 'x';
    }
    AutoString8 same_row("BEGIN UNLOGGED BATCH ");
    AutoString8 many_rows("BEGIN UNLOGGED BATCH ");
    for (U64 i = 0; i < 500; i++) {
        same_row  = same_row + String8("INSERT INTO ks.t (k, v) VALUES (0, '") + value + String8("'); ");
        many_rows = many_rows + String8(fmt("INSERT INTO ks.t (k, v) VALUES (%llu, '", (unsigned long long)i)) + value + String8("'); ");
    }
    same_row  = same_row + String8("APPLY BATCH;");
    many_rows = many_rows + String8("APPLY BATCH;");
    exec(d, same_row);
    CHECK(failure_of(d, many_rows).message == "Batch too large");
}

TEST_CASE("a batch past the warning threshold warns the client and is applied", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v text);");
    exec(d, "CREATE TABLE ks.u (k int PRIMARY KEY, v text);");
    AutoString8 value(U64(100));
    for (U64 i = 0; i < value.length; i++) {
        value.c_str[i] = 'x';
    }
    auto batch = [&](U64 rows, bool two_tables) {
        AutoString8 out("BEGIN BATCH ");
        for (U64 i = 0; i < rows; i++) {
            String8 table = two_tables && i % 2 == 1 ? String8("ks.u") : String8("ks.t");
            out           = out + String8("INSERT INTO ") + table + String8(fmt(" (k, v) VALUES (%llu, '", (unsigned long long)i)) + value + String8("'); ");
        }
        return out + String8("APPLY BATCH;");
    };
    auto warnings_of = [&](String8 cql) {
        CollectedRows           collected;
        engine::ExecutionResult result = run(d, cql, collect_rows(collected));
        CHECK(!type_matches_tag<engine::Failure>(result));
        return move(collected.warnings);
    };

    // under 5 KiB of values: no warning
    CHECK(warnings_of(batch(10, false)).length == 0);

    DynamicArray<AutoString8> warned = warnings_of(batch(60, true));
    REQUIRE(warned.length == 1);
    CHECK(contains(String8(warned[0]), "Batch for [ks.t, ks.u] is of size "));
    CHECK(contains(String8(warned[0]), "exceeding specified threshold of 5120 bytes"));
    // the even rows of the second batch and rows 0 to 9 of the first
    CHECK(select_text(d, "SELECT count(*) FROM ks.t;") == "35");
    CHECK(select_text(d, "SELECT count(*) FROM ks.u;") == "30");

    // one statement is never held to the batch thresholds
    AutoString8 big(U64(6000));
    for (U64 i = 0; i < big.length; i++) {
        big.c_str[i] = 'y';
    }
    CHECK(warnings_of(AutoString8("BEGIN BATCH INSERT INTO ks.t (k, v) VALUES (0, '") + big + String8("'); APPLY BATCH;")).length == 0);
}

TEST_CASE("parentheses around one term make a tuple where a tuple is expected and group otherwise", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, one frozen<tuple<int>>, two frozen<tuple<int, int>>, nested frozen<tuple<tuple<tuple<int>>>>, b frozen<tuple<boolean>>, l list<frozen<tuple<int>>>, v int);");

    exec(d, "INSERT INTO ks.t (k, one, two, nested, b, l, v) VALUES (0, (1), (2), (((3))), (True), [(4), (5)], (6));");
    CHECK(select_text(d, "SELECT one, two, nested, b, l, v FROM ks.t WHERE k = 0;") == "(1), (2, null), (((3))), (1), [(4), (5)], 6"); // the helper prints true as 1

    // spaces inside the parentheses; parentheses inside a tuple group an element that is not one
    exec(d, "UPDATE ks.t SET two = ( ( 7 ) , 8 ) WHERE k = (1);");
    CHECK(select_text(d, "SELECT two FROM ks.t WHERE k = 1;") == "(7, 8)");
    exec(d, "UPDATE ks.t SET one = ( 9 ) WHERE k = 1;");
    CHECK(select_text(d, "SELECT one FROM ks.t WHERE k = 1;") == "(9)");
    CHECK(select_text(d, "SELECT k FROM ks.t WHERE one = (9) ALLOW FILTERING;") == "1");

    // a tuple that does not fit its column
    CHECK(failure_of(d, "INSERT INTO ks.t (k, one) VALUES (2, (1, 2));").message.length > 0);
    CHECK(failure_of(d, "INSERT INTO ks.t (k, nested) VALUES (2, ((3)));").message.length > 0);
    CHECK(select_text(d, "SELECT k FROM ks.t WHERE k = 2;") == "");

    // a string in parentheses is a tuple of that string, not the tuple's string form
    exec(d, "CREATE TABLE ks.s (k int PRIMARY KEY, t frozen<tuple<text>>, u frozen<tuple<text, int>>);");
    exec(d, "INSERT INTO ks.s (k, t, u) VALUES (0, ('a:b:c'), 'x:1');");
    CHECK(select_text(d, "SELECT t, u FROM ks.s;") == "(a:b:c), (x, 1)");

    exec(d, "CREATE TABLE ks.m (k int PRIMARY KEY, m map<boolean, boolean>, t frozen<tuple<map<boolean, int>>>);");
    exec(d, "INSERT INTO ks.m (k, m, t) VALUES (0, {True: False}, ({false: 1}));");
    CHECK(select_text(d, "SELECT m, t FROM ks.m;") == "{1: 0}, ({0: 1})"); // the helper prints booleans as 0 and 1

    // a cast still reads as one, and `(true)` is a term, not a cast to a type named true
    exec(d, "INSERT INTO ks.t (k, v) VALUES (3, (int) 4);");
    CHECK(select_text(d, "SELECT v FROM ks.t WHERE k = 3;") == "4");
}

TEST_CASE("a number keeps its digits in a decimal and must fit a float", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, d decimal, f double);");
    exec(d, "INSERT INTO ks.t (k, d) VALUES (0, -123456789012345678901234567890.10);");
    CHECK(select_text(d, "SELECT CAST(d AS text) FROM ks.t WHERE k = 0;") == "-123456789012345678901234567890.10");
    exec(d, "INSERT INTO ks.t (k, d) VALUES (1, -0.0);");
    CHECK(select_text(d, "SELECT CAST(d AS text) FROM ks.t WHERE k = 1;") == "0.0");

    CHECK(failure_of(d, "INSERT INTO ks.t (k, d) VALUES (2, NaN);").kind == engine::FailureKind::Invalid);
    CHECK(failure_of(d, "INSERT INTO ks.t (k, f) VALUES (2, 1e400);").kind == engine::FailureKind::Invalid);
    exec(d, "INSERT INTO ks.t (k, f) VALUES (2, Infinity);");
}

TEST_CASE("a duration gives each unit once, from the largest to the smallest", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, d duration);");
    exec(d, "INSERT INTO ks.t (k, d) VALUES (0, 1y2mo3w4d5h6m7s8ms9us10ns);");
    CHECK(failure_of(d, "INSERT INTO ks.t (k, d) VALUES (0, 1d1y);").kind == engine::FailureKind::Invalid);
    CHECK(failure_of(d, "INSERT INTO ks.t (k, d) VALUES (0, 1h1h);").kind == engine::FailureKind::Invalid);
}

TEST_CASE("timeuuids of one instant order by signed bytes", "[cql.engine][validation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int, c timeuuid, v int, PRIMARY KEY (k, c));");
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES (0, e23f1e00-53a6-11e2-8000-000000000000, 3);");
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES (0, e23f1e00-53a6-11e2-8080-808080808080, 1);");
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES (0, e23f1e00-53a6-11e2-80ff-ffffffffffff, 2);");
    auto rows = select(d, "SELECT v FROM ks.t WHERE k = 0 AND c >= minTimeuuid('2013-01-01 00:05+0000');");
    REQUIRE(rows.rows.length == 3);
    CHECK(rows.rows[0] == "1");
    CHECK(rows.rows[1] == "2");
    CHECK(rows.rows[2] == "3");
}
