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

TEST_CASE("WHERE rejects restrictions that contradict or repeat each other", "[cql.engine][restrictions]") {
    Database d;
    create(d, "CREATE TABLE ks.t (a int, b int, c int, v int, primary key (a, b, c));");

    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE a = 0 AND b = 1 AND b > 0;").message == "Column \"b\" cannot be restricted by both an equality and an inequality relation");
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE a = 0 AND b > 1 AND b > 0;").message == "More than one restriction was found for the start bound on b");
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE a = 0 AND b = 1 AND b = 2;").message == "b cannot be restricted by more than one relation if it includes an Equal");
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE (a, b) = (0, 1);").message == "Multi-column relations can only be applied to clustering columns but was applied to: a");
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE a = 0 AND (c) > (1) ALLOW FILTERING;").message == "Multi-column slice restrictions cannot be used for filtering.");
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE nope = 0;").message == "Undefined column name nope");
    CHECK(failure_of(d, "SELECT nope FROM ks.t;").message == "Undefined column name nope");
}

TEST_CASE("a partition key range or a clustering restriction without the partition filters", "[cql.engine][restrictions]") {
    Database d;
    create(d, "CREATE TABLE ks.t (a int, b int, v int, primary key (a, b));");
    for (S32 a = 0; a < 6; a++) {
        exec(d, String8(AutoString8(fmt("INSERT INTO ks.t (a, b, v) VALUES (%d, 1, %d);", a, a))));
    }

    CHECK(contains(failure_of(d, "SELECT a FROM ks.t WHERE a < 3;").message, "ALLOW FILTERING"));
    CHECK(contains(failure_of(d, "SELECT a FROM ks.t WHERE b = 1;").message, "ALLOW FILTERING"));
    CHECK(select(d, "SELECT a FROM ks.t WHERE a < 3 ALLOW FILTERING;").rows.length == 3);
    CHECK(select(d, "SELECT a FROM ks.t WHERE a >= 2 AND a <= 4 ALLOW FILTERING;").rows.length == 3);
    CHECK(select(d, "SELECT a FROM ks.t WHERE b = 1 ALLOW FILTERING;").rows.length == 6);
    CHECK(select_text(d, "SELECT a FROM ks.t WHERE a IN (2, 2, 2);") == "2");
}

TEST_CASE("SELECT DISTINCT selects only partition and static columns", "[cql.engine][restrictions]") {
    Database d;
    create(d, "CREATE TABLE ks.t (a int, b int, s int static, v int, primary key (a, b));");
    exec(d, "INSERT INTO ks.t (a, b, s, v) VALUES (0, 1, 7, 1);");
    exec(d, "INSERT INTO ks.t (a, b, v) VALUES (0, 2, 2);");

    CHECK(select_text(d, "SELECT DISTINCT a, s FROM ks.t;") == "0, 7");
    CHECK(contains(failure_of(d, "SELECT DISTINCT a, v FROM ks.t;").message, "must only request partition key columns and/or static columns (not v)"));
    CHECK(contains(failure_of(d, "SELECT * FROM ks.t ORDER BY b DESC;").message, "ORDER BY is only supported when the partition key is restricted by an EQ or an IN"));
}

TEST_CASE("collection restrictions compare typed values", "[cql.engine][restrictions]") {
    Database d;
    create(d, "CREATE TABLE ks.t (k int PRIMARY KEY, m map<text, bigint>, l list<duration>);");
    exec(d, "INSERT INTO ks.t (k, m, l) VALUES (0, {'a': 1}, [1h, 2d]);");
    exec(d, "INSERT INTO ks.t (k, m, l) VALUES (1, {'b': 2}, [3mo]);");

    CHECK(select_text(d, "SELECT k FROM ks.t WHERE m CONTAINS 1 ALLOW FILTERING;") == "0");
    CHECK(select_text(d, "SELECT k FROM ks.t WHERE m CONTAINS KEY 'b' ALLOW FILTERING;") == "1");
    CHECK(select_text(d, "SELECT k FROM ks.t WHERE l CONTAINS 3mo ALLOW FILTERING;") == "1");
    CHECK(contains(failure_of(d, "SELECT k FROM ks.t WHERE m > {'a': 1} ALLOW FILTERING;").message, "cannot be restricted by a '>' relation"));
}

TEST_CASE("a clustering range that admits no row is empty", "[cql.engine][restrictions]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int, c int, v int, PRIMARY KEY (k, c));");
    for (S32 c = 0; c < 10; c++) {
        exec(d, AutoString8("INSERT INTO ks.t (k, c, v) VALUES (0, ") + plexdb::to_str(S64(c)) + ", 0);");
    }
    CHECK(select_text(d, "SELECT c FROM ks.t WHERE k = 0 AND c > 7 AND c < 5;") == "");
    CHECK(select_text(d, "SELECT c FROM ks.t WHERE k = 0 AND c > 20 AND c < 30;") == "");
    CHECK(select_text(d, "SELECT c FROM ks.t WHERE k = 0 AND c > 7 AND c < 5 ORDER BY c DESC;") == "");
    CHECK(select_text(d, "SELECT c FROM ks.t WHERE k = 0 AND c > 7 AND c < 9;") == "8");
}

TEST_CASE("a static column added by ALTER reads as null on existing rows", "[cql.engine][restrictions]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int, c int, v int, PRIMARY KEY (k, c));");
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES (0, 0, 1);");
    exec(d, "ALTER TABLE ks.t ADD s int static;");
    CHECK(select_text(d, "SELECT k, c, s, v FROM ks.t;") == "0, 0, null, 1");
    exec(d, "UPDATE ks.t SET s = 5 WHERE k = 0;");
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES (0, 1, 2);");
    CHECK(select_text(d, "SELECT k, c, s, v FROM ks.t;") == "0, 0, 5, 1 | 0, 1, 5, 2");
}

TEST_CASE("tuple relations compare by the column's type", "[cql.engine][restrictions]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k blob, c blob, d int, PRIMARY KEY (k, c, d));");
    exec(d, "INSERT INTO ks.t (k, c, d) VALUES (0x01, 0x31, 1);");
    exec(d, "INSERT INTO ks.t (k, c, d) VALUES (0x01, 0x32, 2);");
    CHECK(select_text(d, "SELECT d FROM ks.t WHERE k = 0x01 AND (c) = (0x31);") == "1");
    CHECK(select_text(d, "SELECT d FROM ks.t WHERE k = 0x01 AND (c) > (0x31);") == "2");
    CHECK(select_text(d, "SELECT d FROM ks.t WHERE k = 0x01 AND (c) IN ((0x), (0x32));") == "2");
    CHECK(select_text(d, "SELECT d FROM ks.t WHERE k = 0x01 AND (c, d) = (0x31, 1);") == "1");
}

TEST_CASE("a negated duration keeps its value", "[cql.engine][restrictions]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, d duration);");
    exec(d, "INSERT INTO ks.t (k, d) VALUES (0, -P1DT1H);");
    CHECK(select_text(d, "SELECT d FROM ks.t;") == "-1d1h");
}

TEST_CASE("relations no clause supports are rejected", "[cql.engine][restrictions]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int, c int, l list<int>, m map<text, int>, PRIMARY KEY (k, c));");
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE k = 1 AND c != 5;").message == "Unsupported \"!=\" relation: c != 5");
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE k = 1 AND (c) != (5);").message == "Unsupported \"!=\" relation: (c) != 5");
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE token(k) != 5;").kind == engine::FailureKind::Invalid);
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE m['a'] != 5 ALLOW FILTERING;").message == "Unsupported \"!=\" relation: m['a'] != 5");
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE l[0] = 1 ALLOW FILTERING;").message == "Indexes on list entries (l[index] = value) are not currently supported.");
}

TEST_CASE("a token relation compares with a token", "[cql.engine][restrictions]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (a int, b int, PRIMARY KEY ((a, b)));");
    exec(d, "INSERT INTO ks.t (a, b) VALUES (1, 2);");
    CHECK(select_text(d, "SELECT a FROM ks.t WHERE token(a, b) = token(1, 2);") == "1");
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE token(a, b) > token(1);").message == "Invalid number of arguments in call to function system.token: 2 required but 1 provided");
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE token(a, b) > token(1, 'a');").message == "Type error: 'a' cannot be passed as argument 1 of function system.token of type int");
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE token(a, b) > 'a';").kind == engine::FailureKind::Invalid);
    CHECK(failure_of(d, "SELECT * FROM ks.t WHERE token(a, b) > 99999999999999999999;").kind == engine::FailureKind::Invalid);
}

TEST_CASE("IN lists on several key columns read each combination once, up to a limit", "[cql.engine][restrictions]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (x int, y decimal, c int, PRIMARY KEY ((x, y), c));");
    exec(d, "INSERT INTO ks.t (x, y, c) VALUES (2, 1.0, 5);");
    exec(d, "INSERT INTO ks.t (x, y, c) VALUES (2, 1.00, 6);");
    exec(d, "INSERT INTO ks.t (x, y, c) VALUES (1, 3, 7);");
    // equal decimals of different scales are different partitions
    CHECK(select_text(d, "SELECT c FROM ks.t WHERE x IN (2, 1, 2) AND y IN (3, 1.0, 1.00, 1.0);") == "7 | 6 | 5");

    AutoString8 thousand = "0"_as;
    for (S64 i = 1; i < 1000; i++) {
        thousand += ", "_as + to_str(i);
    }
    AutoString8 where = " WHERE x IN ("_as + thousand + ") AND y IN (" + thousand + ");";
    CHECK(failure_of(d, "SELECT * FROM ks.t"_as + where).kind == engine::FailureKind::Invalid);
    CHECK(failure_of(d, "DELETE FROM ks.t"_as + where).kind == engine::FailureKind::Invalid);
}

TEST_CASE("equal decimals of a clustering IN name one row", "[cql.engine][restrictions]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int, c decimal, n counter, PRIMARY KEY (k, c));");
    exec(d, "UPDATE ks.t SET n = n + 1 WHERE k = 0 AND c IN (1.0, 1.00);");
    CHECK(select_text(d, "SELECT n FROM ks.t WHERE k = 0 AND c IN (1.00, 1.0);") == "1");
}
