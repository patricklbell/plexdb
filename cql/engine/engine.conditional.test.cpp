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

    AutoString8 columns_of(Database& d, String8 cql) {
        CollectedRows rows = select(d, cql);
        AutoString8   out{""};
        String8       separator = "";
        for (const auto& column : rows.columns) {
            out       = out + separator + column.name;
            separator = ", ";
        }
        return out;
    }

    AutoString8 failure_of(Database& d, String8 cql) {
        engine::ExecutionResult result = run(d, cql, discard_rows());
        REQUIRE(type_matches_tag<engine::Failure>(result));
        return AutoString8(get<engine::Failure>(result).message);
    }

    void create(Database& d, String8 table) {
        exec(d, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};");
        exec(d, table);
    }
}

TEST_CASE("Conditional statements write only when their condition holds", "[cql][engine][conditional]") {
    Database d;
    create(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v1 int, v2 text);");

    SECTION("IF NOT EXISTS inserts once and then reports the existing row") {
        CHECK(rows_of(d, "INSERT INTO ks.t (k, v1, v2) VALUES (0, 1, 'a') IF NOT EXISTS;") == "1");
        CHECK(columns_of(d, "INSERT INTO ks.t (k, v1, v2) VALUES (0, 2, 'b') IF NOT EXISTS;") == "[applied], k, v1, v2");
        CHECK(rows_of(d, "INSERT INTO ks.t (k, v1, v2) VALUES (0, 2, 'b') IF NOT EXISTS;") == "0, 0, 1, a");
        CHECK(rows_of(d, "SELECT v1, v2 FROM ks.t WHERE k = 0;") == "1, a");
    }

    SECTION("IF EXISTS applies only to an existing row") {
        CHECK(rows_of(d, "UPDATE ks.t SET v1 = 5 WHERE k = 0 IF EXISTS;") == "0");
        CHECK(rows_of(d, "SELECT * FROM ks.t;") == "");
        exec(d, "INSERT INTO ks.t (k, v1) VALUES (0, 1);");
        CHECK(rows_of(d, "UPDATE ks.t SET v1 = 5 WHERE k = 0 IF EXISTS;") == "1");
        CHECK(rows_of(d, "DELETE FROM ks.t WHERE k = 0 IF EXISTS;") == "1");
        CHECK(rows_of(d, "SELECT * FROM ks.t;") == "");
    }

    SECTION("a failed condition reports the values it compared") {
        exec(d, "INSERT INTO ks.t (k, v1, v2) VALUES (0, 2, 'foo');");
        CHECK(rows_of(d, "UPDATE ks.t SET v1 = 3 WHERE k = 0 IF v1 = 4;") == "0, 2");
        CHECK(rows_of(d, "UPDATE ks.t SET v1 = 3 WHERE k = 0 IF v1 IN (1, 2) AND v2 = 'bar';") == "0, 2, foo");
        CHECK(rows_of(d, "UPDATE ks.t SET v1 = 3 WHERE k = 0 IF v1 > 1 AND v2 != null;") == "1");
        CHECK(rows_of(d, "SELECT v1 FROM ks.t WHERE k = 0;") == "3");
    }

    SECTION("a null condition holds for an absent value") {
        CHECK(rows_of(d, "UPDATE ks.t SET v1 = 1 WHERE k = 0 IF v2 = null;") == "1");
        CHECK(rows_of(d, "UPDATE ks.t SET v1 = 2 WHERE k = 0 IF v2 != null;") == "0, null");
    }

    SECTION("invalid conditions are rejected") {
        CHECK(failure_of(d, "UPDATE ks.t SET v1 = 1 WHERE k = 0 IF k = 0;") == "PRIMARY KEY column 'k' cannot have IF conditions");
        CHECK(failure_of(d, "UPDATE ks.t SET v1 = 1 WHERE k = 0 IF v1 < null;") == "Invalid comparison with null for operator \"<\"");
        CHECK(failure_of(d, "UPDATE ks.t SET v1 = 1 WHERE k = 0 IF v1 CONTAINS 1;") == "Cannot use CONTAINS on non-collection column v1");
        CHECK(failure_of(d, "UPDATE ks.t USING TIMESTAMP 5 SET v1 = 1 WHERE k = 0 IF v1 = 1;") == "Cannot provide custom timestamp for conditional updates");
    }
}

TEST_CASE("Conditions read collections, elements and static columns", "[cql][engine][conditional]") {
    Database d;
    create(d, "CREATE TABLE ks.t (k int, c int, s int static, l list<text>, m map<text, int>, PRIMARY KEY (k, c));");
    exec(d, "INSERT INTO ks.t (k, c, s, l, m) VALUES (0, 0, 7, ['a', 'b'], {'x': 1});");

    CHECK(rows_of(d, "UPDATE ks.t SET l = ['c'] WHERE k = 0 AND c = 0 IF l[1] = 'b' AND m['x'] = 1;") == "1");
    CHECK(rows_of(d, "UPDATE ks.t SET m = {} WHERE k = 0 AND c = 0 IF m CONTAINS KEY 'y';") == "0, {x: 1}");
    CHECK(rows_of(d, "UPDATE ks.t SET s = 8 WHERE k = 0 IF s = 7;") == "1");
    CHECK(rows_of(d, "UPDATE ks.t SET s = 9 WHERE k = 0 IF s = 7;") == "0, 8");
    // a non-frozen collection holds no empty value
    CHECK(rows_of(d, "UPDATE ks.t SET m = {'z': 2} WHERE k = 1 AND c = 0 IF m = {};") == "1");
}

TEST_CASE("A conditional batch applies all of its statements or none", "[cql][engine][conditional]") {
    Database d;
    create(d, "CREATE TABLE ks.t (k int, c int, v int, PRIMARY KEY (k, c));");
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES (0, 0, 1);");

    String8 failing = "BEGIN BATCH "
                      "UPDATE ks.t SET v = 2 WHERE k = 0 AND c = 0 IF v = 5; "
                      "INSERT INTO ks.t (k, c, v) VALUES (0, 1, 1); "
                      "APPLY BATCH;";
    CHECK(columns_of(d, failing) == "[applied], k, c, v");
    CHECK(rows_of(d, failing) == "0, 0, 0, 1");
    CHECK(rows_of(d, "SELECT c, v FROM ks.t WHERE k = 0;") == "0, 1");

    CHECK(rows_of(d, "BEGIN BATCH "
                     "UPDATE ks.t SET v = 2 WHERE k = 0 AND c = 0 IF v = 1; "
                     "INSERT INTO ks.t (k, c, v) VALUES (0, 1, 1) IF NOT EXISTS; "
                     "APPLY BATCH;")
          == "1");
    CHECK(rows_of(d, "SELECT c, v FROM ks.t WHERE k = 0;") == "0, 2 | 1, 1");

    CHECK(failure_of(d, "BEGIN BATCH "
                        "UPDATE ks.t SET v = 2 WHERE k = 0 AND c = 0 IF v = 1; "
                        "UPDATE ks.t SET v = 2 WHERE k = 1 AND c = 0; "
                        "APPLY BATCH;")
          == "Batch with conditions cannot span multiple partitions");
}

TEST_CASE("Batches keep counter and regular writes apart", "[cql][engine][batch]") {
    Database d;
    create(d, "CREATE TABLE ks.counts (k int PRIMARY KEY, n counter);");
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int);");

    CHECK(failure_of(d, "BEGIN COUNTER BATCH UPDATE ks.counts SET n = n + 1 WHERE k = 0; INSERT INTO ks.t (k, v) VALUES (0, 0); APPLY BATCH;") == "Only counter mutations are allowed in COUNTER batches");
    CHECK(failure_of(d, "BEGIN UNLOGGED BATCH UPDATE ks.counts SET n = n + 1 WHERE k = 0; INSERT INTO ks.t (k, v) VALUES (0, 0); APPLY BATCH;") == "Counter and non-counter mutations cannot exist in the same batch");
    CHECK(failure_of(d, "BEGIN BATCH UPDATE ks.counts SET n = n + 1 WHERE k = 0; APPLY BATCH;") == "Cannot include a counter statement in a logged batch");
    exec(d, "BEGIN UNLOGGED BATCH UPDATE ks.counts SET n = n + 1 WHERE k = 0; APPLY BATCH;");
    CHECK(rows_of(d, "SELECT n FROM ks.counts WHERE k = 0;") == "1");
}

TEST_CASE("List element writes need an element at the index", "[cql][engine][collections]") {
    Database d;
    create(d, "CREATE TABLE ks.t (k int, c int, l list<int>, PRIMARY KEY (k, c));");
    exec(d, "INSERT INTO ks.t (k, c, l) VALUES (0, 0, [1, 2]);");

    CHECK(failure_of(d, "UPDATE ks.t SET l[2] = 3 WHERE k = 0 AND c = 0;") == "List index 2 out of bound, list has size 2");
    CHECK(failure_of(d, "UPDATE ks.t SET l[0] = 3 WHERE k = 0 AND c = 1;") == "Attempted to set an element on a list which is null");
    CHECK(failure_of(d, "DELETE l[0] FROM ks.t WHERE k = 0 AND c = 1;") == "Attempted to delete an element from a list which is null");
    // a failing row fails the whole statement
    CHECK(failure_of(d, "UPDATE ks.t SET l[0] = 9 WHERE k = 0 AND c IN (0, 1);") == "Attempted to set an element on a list which is null");
    CHECK(rows_of(d, "SELECT l FROM ks.t WHERE k = 0 AND c = 0;") == "[1, 2]");
    exec(d, "UPDATE ks.t SET l[1] = 5 WHERE k = 0 AND c = 0;");
    CHECK(rows_of(d, "SELECT l FROM ks.t WHERE k = 0 AND c = 0;") == "[1, 5]");
}

TEST_CASE("Multi-column relations name clustering columns in key order", "[cql][engine]") {
    Database d;
    create(d, "CREATE TABLE ks.t (k int, a int, b int, c int, PRIMARY KEY (k, a, b, c));");
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE k = 0 AND (a, c) > (1, 0);") == "Clustering columns must appear in the PRIMARY KEY order in multi-column relations");
    CHECK(rows_of(d, "SELECT * FROM ks.t WHERE k = 0 AND (a, b) > (1, 0);") == "");
}
