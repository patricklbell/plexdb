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

    void create(Database& d, String8 table) {
        exec(d, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};");
        exec(d, table);
    }
}

TEST_CASE("WHERE rejects restrictions that contradict or repeat each other", "[cql][engine][restrictions]") {
    Database d;
    create(d, "CREATE TABLE ks.t (a int, b int, c int, v int, primary key (a, b, c));");

    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE a = 0 AND b = 1 AND b > 0;") == String8("Column \"b\" cannot be restricted by both an equality and an inequality relation"));
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE a = 0 AND b > 1 AND b > 0;") == String8("More than one restriction was found for the start bound on b"));
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE a = 0 AND b = 1 AND b = 2;") == String8("b cannot be restricted by more than one relation if it includes an Equal"));
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE (a, b) = (0, 1);") == String8("Multi-column relations can only be applied to clustering columns but was applied to: a"));
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE a = 0 AND (c) > (1) ALLOW FILTERING;") == String8("Multi-column slice restrictions cannot be used for filtering."));
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE nope = 0;") == String8("Undefined column name nope"));
    CHECK(failure_of(d, "SELECT nope FROM ks.t;") == String8("Undefined column name nope"));
}

TEST_CASE("A partition key range or a clustering restriction without the partition filters", "[cql][engine][restrictions]") {
    Database d;
    create(d, "CREATE TABLE ks.t (a int, b int, v int, primary key (a, b));");
    for (S32 a = 0; a < 6; a++) {
        exec(d, String8(AutoString8(fmt("INSERT INTO ks.t (a, b, v) VALUES (%d, 1, %d);", a, a))));
    }

    CHECK(contains(failure_of(d, "SELECT a FROM ks.t WHERE a < 3;"), "ALLOW FILTERING"));
    CHECK(contains(failure_of(d, "SELECT a FROM ks.t WHERE b = 1;"), "ALLOW FILTERING"));
    CHECK(select(d, "SELECT a FROM ks.t WHERE a < 3 ALLOW FILTERING;").rows.length == 3);
    CHECK(select(d, "SELECT a FROM ks.t WHERE a >= 2 AND a <= 4 ALLOW FILTERING;").rows.length == 3);
    CHECK(select(d, "SELECT a FROM ks.t WHERE b = 1 ALLOW FILTERING;").rows.length == 6);
    CHECK(rows_of(d, "SELECT a FROM ks.t WHERE a IN (2, 2, 2);") == "2");
}

TEST_CASE("SELECT DISTINCT selects only partition and static columns", "[cql][engine][restrictions]") {
    Database d;
    create(d, "CREATE TABLE ks.t (a int, b int, s int static, v int, primary key (a, b));");
    exec(d, "INSERT INTO ks.t (a, b, s, v) VALUES (0, 1, 7, 1);");
    exec(d, "INSERT INTO ks.t (a, b, v) VALUES (0, 2, 2);");

    CHECK(rows_of(d, "SELECT DISTINCT a, s FROM ks.t;") == "0, 7");
    CHECK(contains(failure_of(d, "SELECT DISTINCT a, v FROM ks.t;"), "must only request partition key columns and/or static columns (not v)"));
    CHECK(contains(failure_of(d, "SELECT * FROM ks.t ORDER BY b DESC;"), "ORDER BY is only supported when the partition key is restricted by an EQ or an IN"));
}

TEST_CASE("Collection restrictions compare typed values", "[cql][engine][restrictions]") {
    Database d;
    create(d, "CREATE TABLE ks.t (k int PRIMARY KEY, m map<text, bigint>, l list<duration>);");
    exec(d, "INSERT INTO ks.t (k, m, l) VALUES (0, {'a': 1}, [1h, 2d]);");
    exec(d, "INSERT INTO ks.t (k, m, l) VALUES (1, {'b': 2}, [3mo]);");

    CHECK(rows_of(d, "SELECT k FROM ks.t WHERE m CONTAINS 1 ALLOW FILTERING;") == "0");
    CHECK(rows_of(d, "SELECT k FROM ks.t WHERE m CONTAINS KEY 'b' ALLOW FILTERING;") == "1");
    CHECK(rows_of(d, "SELECT k FROM ks.t WHERE l CONTAINS 3mo ALLOW FILTERING;") == "1");
    CHECK(contains(failure_of(d, "SELECT k FROM ks.t WHERE m > {'a': 1} ALLOW FILTERING;"), "cannot be restricted by a '>' relation"));
}

TEST_CASE("A clustering range that admits no row is empty", "[cql][engine][restrictions]") {
    Database d;
    exec(d, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};");
    exec(d, "CREATE TABLE ks.t (k int, c int, v int, PRIMARY KEY (k, c));");
    for (S32 c = 0; c < 10; c++) {
        exec(d, AutoString8("INSERT INTO ks.t (k, c, v) VALUES (0, ") + plexdb::to_str(S64(c)) + ", 0);");
    }
    CHECK(rows_of(d, "SELECT c FROM ks.t WHERE k = 0 AND c > 7 AND c < 5;") == "");
    CHECK(rows_of(d, "SELECT c FROM ks.t WHERE k = 0 AND c > 20 AND c < 30;") == "");
    CHECK(rows_of(d, "SELECT c FROM ks.t WHERE k = 0 AND c > 7 AND c < 5 ORDER BY c DESC;") == "");
    CHECK(rows_of(d, "SELECT c FROM ks.t WHERE k = 0 AND c > 7 AND c < 9;") == "8");
}

TEST_CASE("A static column added by ALTER reads as null on existing rows", "[cql][engine][restrictions]") {
    Database d;
    exec(d, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};");
    exec(d, "CREATE TABLE ks.t (k int, c int, v int, PRIMARY KEY (k, c));");
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES (0, 0, 1);");
    exec(d, "ALTER TABLE ks.t ADD s int static;");
    CHECK(rows_of(d, "SELECT k, c, s, v FROM ks.t;") == "0, 0, null, 1");
    exec(d, "UPDATE ks.t SET s = 5 WHERE k = 0;");
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES (0, 1, 2);");
    CHECK(rows_of(d, "SELECT k, c, s, v FROM ks.t;") == "0, 0, 5, 1 | 0, 1, 5, 2");
}

TEST_CASE("Tuple relations compare by the column's type", "[cql][engine][restrictions]") {
    Database d;
    exec(d, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};");
    exec(d, "CREATE TABLE ks.t (k blob, c blob, d int, PRIMARY KEY (k, c, d));");
    exec(d, "INSERT INTO ks.t (k, c, d) VALUES (0x01, 0x31, 1);");
    exec(d, "INSERT INTO ks.t (k, c, d) VALUES (0x01, 0x32, 2);");
    CHECK(rows_of(d, "SELECT d FROM ks.t WHERE k = 0x01 AND (c) = (0x31);") == "1");
    CHECK(rows_of(d, "SELECT d FROM ks.t WHERE k = 0x01 AND (c) > (0x31);") == "2");
    CHECK(rows_of(d, "SELECT d FROM ks.t WHERE k = 0x01 AND (c) IN ((0x), (0x32));") == "2");
    CHECK(rows_of(d, "SELECT d FROM ks.t WHERE k = 0x01 AND (c, d) = (0x31, 1);") == "1");
}

TEST_CASE("A negated duration keeps its value", "[cql][engine][restrictions]") {
    Database d;
    exec(d, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};");
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, d duration);");
    exec(d, "INSERT INTO ks.t (k, d) VALUES (0, -P1DT1H);");
    CHECK(rows_of(d, "SELECT d FROM ks.t;") == "0mo-1d-3600000000000ns");
}
