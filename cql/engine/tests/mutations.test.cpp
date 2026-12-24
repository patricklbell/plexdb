#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.sort;
import plexdb.dynamic.containers;

import cql.engine;
import cql.test.engine_helpers;

using namespace plexdb;
using namespace cql;
using namespace cql::test;

namespace {
    // one partition with a row for each (a, b, c) of 0..1
    void create_rows(Database& d, String8 clustering_order) {
        create_keyspace(d);
        exec(d, AutoString8("CREATE TABLE ks.t (k int, a int, b int, c int, v int, m map<int, int>, l list<int>, PRIMARY KEY (k, a, b, c))") + clustering_order + ";");
        for (U64 i = 0; i < 8; i++) {
            exec(d, fmt("INSERT INTO ks.t (k, a, b, c, v) VALUES (0, %d, %d, %d, 1);", int(i >> 2), int((i >> 1) & 1), int(i & 1)));
        }
    }

    // the digits of each row's clustering key, in ascending order
    AutoString8 rows_left(Database& d) {
        DynamicArray<AutoString8> rows = select(d, "SELECT a, b, c FROM ks.t WHERE k = 0;").rows;
        for (AutoString8& row : rows) {
            row = AutoString8(String8(row.c_str, 1)) + String8(row.c_str + 3, 1) + String8(row.c_str + 6, 1);
        }
        sort::sort<AutoString8, U64>(rows);
        return join(rows, " ");
    }

    const String8 EVERY_ROW = "000 001 010 011 100 101 110 111";
}

TEST_CASE("DELETE removes exactly the rows its WHERE clause selects", "[cql.engine][mutations]") {
    struct Case {
        String8 where;
        String8 left;
    };
    const Case cases[] = {
        {                          "a = 1",             "000 001 010 011"},
        {                "a = 1 AND b > 0",     "000 001 010 011 100 101"},
        {                "a = 1 AND b < 1",     "000 001 010 011 110 111"},
        {     "a = 1 AND b >= 0 AND b < 1",     "000 001 010 011 110 111"},
        {     "a = 1 AND b = 1 AND c >= 1", "000 001 010 011 100 101 110"},
        {      "a = 1 AND b = 1 AND c = 1", "000 001 010 011 100 101 110"},
        {                       "a IN (0)",             "100 101 110 111"},
        {          "a IN (0, 1) AND b = 0",             "010 011 110 111"},
        {"a IN (0, 1) AND b = 0 AND c > 0",     "000 010 011 100 110 111"},
        {     "(a, b) IN ((0, 1), (1, 0))",             "000 001 110 111"},
        {                "(a, b) = (0, 1)",     "000 001 100 101 110 111"},
        {                "(a, b) > (0, 1)",             "000 001 010 011"},
        {         "(a, b, c) >= (0, 1, 1)",                 "000 001 010"},
        {                        "a IN ()",                     EVERY_ROW},
        {                          "a = 7",                     EVERY_ROW},
    };
    for (String8 order : {String8(""), String8(" WITH CLUSTERING ORDER BY (a DESC, b DESC, c DESC)")}) {
        for (const Case& c : cases) {
            Database d;
            create_rows(d, order);
            INFO(c.where << order);
            exec(d, AutoString8("DELETE FROM ks.t WHERE k = 0 AND ") + c.where + ";");
            CHECK(rows_left(d) == c.left);
        }
    }
}

TEST_CASE("DELETE rejects a WHERE clause that selects no range of rows", "[cql.engine][mutations]") {
    Database d;
    create_rows(d, " WITH CLUSTERING ORDER BY (a ASC, b DESC, c ASC)");
    CHECK(failure_of(d, "DELETE FROM ks.t WHERE a = 0;").message == "Some partition key parts are missing: k");
    CHECK(failure_of(d, "DELETE FROM ks.t WHERE k = 0 AND b = 1;").message == "PRIMARY KEY column \"b\" cannot be restricted as preceding column \"a\" is not restricted");
    CHECK(failure_of(d, "DELETE FROM ks.t WHERE k = 0 AND a > 0 AND b = 1;").message == "Clustering column \"b\" cannot be restricted (preceding column \"a\" is restricted by a non-EQ relation)");
    CHECK(failure_of(d, "DELETE FROM ks.t WHERE k = 0 AND (a, b) > (0, 1);").message == "Multi-column slices over columns with different clustering orders are not supported in modification statements");
    CHECK(failure_of(d, "DELETE FROM ks.t WHERE k = 0 AND a != 1;").kind == engine::FailureKind::Invalid);
    CHECK(rows_left(d) == EVERY_ROW);
}

TEST_CASE("UPDATE rejects values and keys that do not fit their column", "[cql.engine][mutations]") {
    Database d;
    create_rows(d, "");
    auto update = [](String8 assignment) {
        return AutoString8("UPDATE ks.t SET ") + assignment + " WHERE k = 0 AND a = 0 AND b = 0 AND c = 0;";
    };
    CHECK(failure_of(d, update("v = 'abc'")).message == "Invalid STRING constant (abc) for \"v\" of type int");
    CHECK(failure_of(d, update("k = 3")).message == "PRIMARY KEY part k found in SET part");
    CHECK(failure_of(d, update("m[null] = 3")).message == "Invalid null value for map key of m");
    CHECK(failure_of(d, update("m['x'] = 3")).message == "Invalid STRING constant (x) for \"key(m)\" of type int");
    CHECK(failure_of(d, update("m[1] = 'x'")).message == "Invalid STRING constant (x) for \"value(m)\" of type int");
    CHECK(failure_of(d, update("l[null] = 3")).message == "Invalid null value for list index of l");
    CHECK(select_text(d, "SELECT v, m, l FROM ks.t WHERE k = 0 AND a = 0 AND b = 0 AND c = 0;") == "1, null, null");
}

TEST_CASE("the changes an UPDATE makes to one map reconcile whatever their order", "[cql.engine][mutations]") {
    Database d;
    create_rows(d, "");
    auto map_after = [&](String8 assignments) {
        exec(d, "UPDATE ks.t SET m = {1: 1, 2: 2} WHERE k = 0 AND a = 0 AND b = 0 AND c = 0;");
        exec(d, AutoString8("UPDATE ks.t SET ") + assignments + " WHERE k = 0 AND a = 0 AND b = 0 AND c = 0;");
        return select_text(d, "SELECT m FROM ks.t WHERE k = 0 AND a = 0 AND b = 0 AND c = 0;");
    };
    CHECK(map_after("m[3] = 3, m = m - {1}") == "{2: 2, 3: 3}");
    CHECK(map_after("m[1] = 9, m = m - {1}") == "{2: 2}");
    CHECK(map_after("m = m - {1}, m[1] = 9") == "{2: 2}");
    CHECK(map_after("m[1] = 5, m[1] = 4") == "{1: 5, 2: 2}");
    CHECK(failure_of(d, "UPDATE ks.t SET m = {1: 1}, m[2] = 2 WHERE k = 0 AND a = 0 AND b = 0 AND c = 0;").message == "Multiple incompatible setting of column m");
}

TEST_CASE("a frozen collection set to null is null and set to empty is empty", "[cql.engine][mutation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, m frozen<map<int, int>>, s frozen<set<int>>);");
    exec(d, "INSERT INTO ks.t (k, m, s) VALUES (0, {1: 1}, {1});");

    exec(d, "UPDATE ks.t SET m = {}, s = {} WHERE k = 0;");
    CHECK(select_text(d, "SELECT m, s FROM ks.t;") == "{}, {}");
    exec(d, "UPDATE ks.t SET m = null WHERE k = 0;");
    CHECK(select_text(d, "SELECT m, s FROM ks.t;") == "null, {}");
    exec(d, "DELETE s FROM ks.t WHERE k = 0;");
    CHECK(select_text(d, "SELECT m, s FROM ks.t;") == "null, null");
}

TEST_CASE("an invalid value or condition is reported before a missing key column", "[cql.engine][mutation]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int, c int, v text, t frozen<tuple<int, text>>, PRIMARY KEY (k, c));");

    CHECK(contains(String8(failure_of(d, "INSERT INTO ks.t (k, t) VALUES (1, '1:2:3');").message), "too many elements"));
    CHECK(contains(String8(failure_of(d, "UPDATE ks.t SET v = 'B' WHERE k = 0 IF v CONTAINS 'A';").message), "Cannot use CONTAINS"));
    CHECK(contains(String8(failure_of(d, "INSERT INTO ks.t (k, t) VALUES (1, '1:2');").message), "PRIMARY KEY part c"));
}

TEST_CASE("+= and -= add to and subtract from a column", "[cql.engine][mutations]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, l list<int>, s set<int>);");
    exec(d, "UPDATE ks.t SET l += [1, 2], s += {3, 4} WHERE k = 0;");
    exec(d, "UPDATE ks.t SET l += [1, 5], s -= {3} WHERE k = 0;");
    exec(d, "UPDATE ks.t SET l -= [1] WHERE k = 0;");
    CHECK(select_text(d, "SELECT l, s FROM ks.t;") == "[2, 5], {4}");
    exec(d, "CREATE TABLE ks.c (k int PRIMARY KEY, n counter);");
    exec(d, "UPDATE ks.c SET n += 5 WHERE k = 0;");
    exec(d, "UPDATE ks.c SET n -= 2 WHERE k = 0;");
    CHECK(select_text(d, "SELECT n FROM ks.c;") == "3");
}

TEST_CASE("only a list takes elements at its front", "[cql.engine][mutations]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, l list<int>, s set<int>, m map<int, int>);");
    exec(d, "UPDATE ks.t SET l = [1] + l WHERE k = 0;");
    CHECK(failure_of(d, "UPDATE ks.t SET s = {1} + s WHERE k = 0;").kind == engine::FailureKind::Invalid);
    CHECK(failure_of(d, "UPDATE ks.t SET m = {1: 1} + m WHERE k = 0;").kind == engine::FailureKind::Invalid);
}

TEST_CASE("a TTL is rejected where it has no meaning", "[cql.engine][mutations]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int);");
    exec(d, "CREATE TABLE ks.c (k int PRIMARY KEY, n counter);");
    CHECK(failure_of(d, "BEGIN BATCH USING TTL 5 INSERT INTO ks.t (k, v) VALUES (0, 1); APPLY BATCH;").message == "Global TTL on the BATCH statement is not supported.");
    CHECK(failure_of(d, "UPDATE ks.c USING TTL 5 SET n = n + 1 WHERE k = 0;").message == "Cannot provide custom TTL for counter updates");
    CHECK(failure_of(d, "DELETE FROM ks.t USING TTL 5 WHERE k = 0;").kind == engine::FailureKind::SyntaxError);
}

TEST_CASE("a batch's timestamp reaches a statement that sets its own TTL", "[cql.engine][mutations]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int);");
    exec(d, "BEGIN BATCH USING TIMESTAMP 7 INSERT INTO ks.t (k, v) VALUES (0, 1) USING TTL 1000; APPLY BATCH;");
    CHECK(select_text(d, "SELECT writetime(v) FROM ks.t;") == "7");
}
