#include <catch2/catch_test_macros.hpp>

import plexdb.base;

import cql.engine;
import cql.test.engine_helpers;

using namespace plexdb;
using namespace cql;
using namespace cql::test;

// how Cassandra features that are not implemented should behave. Each case is expected to fail;
// Catch2 reports one that starts to pass, which is when to drop its [!shouldfail] tag

TEST_CASE("User-defined functions run in a selection", "[cql.engine][missing][!shouldfail]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int);");
    exec(d, "INSERT INTO ks.t (k, v) VALUES (0, 21);");
    exec(d, "CREATE FUNCTION ks.twice (a int) CALLED ON NULL INPUT RETURNS int LANGUAGE java AS 'return a * 2;';");
    CHECK(select_text(d, "SELECT ks.twice(v) FROM ks.t;") == "42");
}

TEST_CASE("User-defined aggregates fold the rows of a selection", "[cql.engine][missing][!shouldfail]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int);");
    exec(d, "INSERT INTO ks.t (k, v) VALUES (0, 1);");
    exec(d, "INSERT INTO ks.t (k, v) VALUES (1, 2);");
    exec(d, "CREATE FUNCTION ks.add (state int, a int) CALLED ON NULL INPUT RETURNS int LANGUAGE java AS 'return state + a;';");
    exec(d, "CREATE AGGREGATE ks.total (int) SFUNC add STYPE int INITCOND 0;");
    CHECK(select_text(d, "SELECT ks.total(v) FROM ks.t;") == "3");
}

TEST_CASE("a materialized view holds its base table's rows under another key", "[cql.engine][missing][!shouldfail]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int);");
    exec(d, "CREATE MATERIALIZED VIEW ks.by_v AS SELECT * FROM ks.t WHERE v IS NOT NULL AND k IS NOT NULL PRIMARY KEY (v, k);");
    exec(d, "INSERT INTO ks.t (k, v) VALUES (0, 7);");
    CHECK(select_text(d, "SELECT k FROM ks.by_v WHERE v = 7;") == "0");
}

TEST_CASE("a storage-attached index answers a range of values", "[cql.engine][missing][!shouldfail]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int);");
    exec(d, "CREATE CUSTOM INDEX ON ks.t (v) USING 'StorageAttachedIndex';");
    exec(d, "INSERT INTO ks.t (k, v) VALUES (0, 1);");
    exec(d, "INSERT INTO ks.t (k, v) VALUES (1, 5);");
    CHECK(select_text(d, "SELECT k FROM ks.t WHERE v > 2;") == "1");
}

TEST_CASE("ANN OF returns the rows with the nearest vectors", "[cql.engine][missing][!shouldfail]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v vector<float, 2>);");
    exec(d, "CREATE CUSTOM INDEX ON ks.t (v) USING 'StorageAttachedIndex';");
    exec(d, "INSERT INTO ks.t (k, v) VALUES (0, [1.0, 0.0]);");
    exec(d, "INSERT INTO ks.t (k, v) VALUES (1, [0.0, 1.0]);");
    CHECK(select_text(d, "SELECT k FROM ks.t ORDER BY v ANN OF [0.1, 0.9] LIMIT 1;") == "1");
}

TEST_CASE("similarity functions compare vectors", "[cql.engine][missing][!shouldfail]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v vector<float, 2>);");
    exec(d, "INSERT INTO ks.t (k, v) VALUES (0, [1.0, 2.0]);");
    CHECK(select_text(d, "SELECT similarity_cosine(v, v) FROM ks.t;") == "1");
}

TEST_CASE("a column can have a type named by its Cassandra class", "[cql.engine][missing][!shouldfail]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v 'BytesType');");
    exec(d, "INSERT INTO ks.t (k, v) VALUES (0, 0x01);");
    CHECK(select_text(d, "SELECT v FROM ks.t;") == "0x01");
}

TEST_CASE("a composite type orders its values by component", "[cql.engine][missing][!shouldfail]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int, c 'CompositeType(AsciiType, Int32Type)', PRIMARY KEY (k, c));");
    exec(d, "INSERT INTO ks.t (k, c) VALUES (0, 'a:2');");
    exec(d, "INSERT INTO ks.t (k, c) VALUES (0, 'a:1');");
    CHECK(select(d, "SELECT c FROM ks.t WHERE k = 0;").rows.length == 2);
}

TEST_CASE("a dynamic composite type names the type of each component", "[cql.engine][missing][!shouldfail]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int, c 'DynamicCompositeType(s => UTF8Type, i => Int32Type)', PRIMARY KEY (k, c));");
    exec(d, "INSERT INTO ks.t (k, c) VALUES (0, 's@a:i@1');");
    CHECK(select(d, "SELECT c FROM ks.t WHERE k = 0;").rows.length == 1);
}

TEST_CASE("elements of one collection keep their own timestamps", "[cql.engine][missing][!shouldfail]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, m map<text, int>);");
    exec(d, "UPDATE ks.t USING TIMESTAMP 20 SET m['a'] = 1 WHERE k = 0;");
    exec(d, "UPDATE ks.t USING TIMESTAMP 10 SET m['b'] = 2 WHERE k = 0;");
    CHECK(select_text(d, "SELECT m FROM ks.t;") == "{a: 1, b: 2}");
}

TEST_CASE("arithmetic runs in a selection", "[cql.engine][missing][!shouldfail]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int);");
    exec(d, "INSERT INTO ks.t (k, v) VALUES (0, 2);");
    CHECK(select_text(d, "SELECT v * 2 + 1 FROM ks.t;") == "5");
}
