#include <catch2/catch_test_macros.hpp>
#include <coroutine>

import plexdb.base;
import plexdb.os;
import plexdb.dynamic.containers;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.engine;
import cql.prepared;
import cql.language.statements;
import cql.test.engine_helpers;

using namespace plexdb;
using namespace cql;
using namespace cql::test;

namespace {
    void create_schema(Database& d) {
        create_keyspace(d);
        exec(d, "CREATE TYPE ks.addr (street text, zip int);");
        exec(d, "CREATE TABLE ks.t (p int, c int, s text static, v frozen<addr>, n int, PRIMARY KEY (p, c)) WITH CLUSTERING ORDER BY (c DESC) AND comment = 'hi';");
        exec(d, "CREATE INDEX t_n ON ks.t (n);");
        exec(d, "INSERT INTO ks.t (p, c, s, v, n) VALUES (1, 1, 'static', {street: 'a', zip: 1}, 10);");
        exec(d, "INSERT INTO ks.t (p, c, v, n) VALUES (1, 2, {street: 'b', zip: 2}, 20);");
    }

    void check_schema(Database& d) {
        auto rows = select(d, "SELECT c, s, n FROM ks.t WHERE p = 1;");
        REQUIRE(rows.rows.length == 2);
        CHECK(rows.rows[0] == "2, static, 20");
        CHECK(rows.rows[1] == "1, static, 10");
        auto indexed = select(d, "SELECT c FROM ks.t WHERE n = 10;");
        REQUIRE(indexed.rows.length == 1);
        CHECK(indexed.rows[0] == "1");
        auto udt = select(d, "SELECT v FROM ks.t WHERE p = 1 AND c = 2;");
        REQUIRE(udt.rows.length == 1);
        CHECK(udt.rows[0] == "{street: b, zip: 2}");
    }
}

TEST_CASE("The schema is read back from its tables when the database is reopened", "[cql.engine][schema]") {
    Database d;
    create_schema(d);
    check_schema(d);
    reopen(d);
    check_schema(d);
    exec(d, "INSERT INTO ks.t (p, c, n) VALUES (2, 1, 30);");
    CHECK(select(d, "SELECT p FROM ks.t WHERE n = 30;").rows.length == 1);
}

TEST_CASE("system_schema describes user and built-in tables", "[cql.engine][schema]") {
    Database d;
    create_schema(d);

    auto columns = select(d, "SELECT column_name, kind, position, clustering_order, type FROM system_schema.columns WHERE keyspace_name = 'ks' AND table_name = 't';");
    CHECK(contains(columns.rows, String8("p, partition_key, 0, none, int")));
    CHECK(contains(columns.rows, String8("c, clustering, 0, desc, int")));
    CHECK(contains(columns.rows, String8("s, static, -1, none, text")));
    CHECK(contains(columns.rows, String8("v, regular, -1, none, frozen<addr>")));

    auto table = select(d, "SELECT comment, default_time_to_live, gc_grace_seconds FROM system_schema.tables WHERE keyspace_name = 'ks' AND table_name = 't';");
    REQUIRE(table.rows.length == 1);
    CHECK(table.rows[0] == "hi, 0, 864000");

    auto index = select(d, "SELECT index_name, kind, options FROM system_schema.indexes WHERE keyspace_name = 'ks';");
    REQUIRE(index.rows.length == 1);
    CHECK(index.rows[0] == "t_n, COMPOSITES, {target: n}");

    auto types = select(d, "SELECT type_name, field_names, field_types FROM system_schema.types WHERE keyspace_name = 'ks';");
    REQUIRE(types.rows.length == 1);
    CHECK(types.rows[0] == "addr, [street, zip], [text, int]");

    auto storage = select(d, "SELECT kind, name, slot FROM system_schema.plexdb_storage WHERE keyspace_name = 'ks' AND table_name = 't';");
    CHECK(contains(storage.rows, String8("column, p, 0")));
    CHECK(contains(storage.rows, String8("column, n, 4")));
    CHECK(contains(storage.rows, String8("index, t_n, null")));

    // built-in tables are listed with Cassandra's ids
    auto builtin = select(d, "SELECT id FROM system_schema.tables WHERE keyspace_name = 'system_schema' AND table_name = 'keyspaces';");
    REQUIRE(builtin.rows.length == 1);
    CHECK(builtin.rows[0] == "abac5682-dea6-31c5-b535-b3d6cffd0fb6");
    CHECK(select(d, "SELECT keyspace_name FROM system_schema.keyspaces WHERE keyspace_name = 'system';").rows.length == 1);
    CHECK(select(d, "SELECT table_name FROM system_schema.tables WHERE keyspace_name = 'system' AND table_name = 'local';").rows.length == 1);
    CHECK(select(d, "SELECT column_name FROM system_schema.columns WHERE keyspace_name = 'system' AND table_name = 'local' AND column_name = 'schema_version';").rows.length == 1);
    CHECK(select(d, "SELECT table_name FROM system_schema.tables WHERE keyspace_name = 'system_views';").rows.length == 0);
}

TEST_CASE("Generated tables are computed on read and filtered by key", "[cql.engine][schema]") {
    Database d;
    auto     local = select(d, "SELECT key, release_version FROM system.local WHERE key = 'local';");
    REQUIRE(local.rows.length == 1);
    CHECK(local.rows[0] == "local, 5.0.8");
    CHECK(select(d, "SELECT key FROM system.local WHERE key = 'other';").rows.length == 0);

    d.database.node.address = os::IPv4Address{
        .octets = {10, 1, 2, 3}
    };
    auto addresses = select(d, "SELECT rpc_address, broadcast_address, listen_address FROM system.local;");
    REQUIRE(addresses.rows.length == 1);
    CHECK(addresses.rows[0] == "10.1.2.3, 10.1.2.3, 10.1.2.3");

    auto virtual_keyspaces = select(d, "SELECT keyspace_name FROM system_virtual_schema.keyspaces;");
    CHECK(contains(virtual_keyspaces.rows, String8("system_views")));
    CHECK(contains(virtual_keyspaces.rows, String8("system_virtual_schema")));
    auto virtual_tables = select(d, "SELECT table_name FROM system_virtual_schema.tables WHERE keyspace_name = 'system_views';");
    CHECK(contains(virtual_tables.rows, String8("settings")));
    CHECK(select(d, "SELECT value FROM system_views.settings WHERE name = 'cluster_name';").rows.length == 1);
    const char* disabled_settings[] = {"user_defined_functions_enabled", "materialized_views_enabled"};
    for (const char* name : disabled_settings) {
        INFO(name);
        auto setting = select(d, AutoString8(fmt("SELECT value FROM system_views.settings WHERE name = '%s';", name)));
        REQUIRE(setting.rows.length == 1);
        CHECK(setting.rows[0] == "false");
    }

    // a schema change changes the schema version clients watch
    AutoString8 before = select(d, "SELECT schema_version FROM system.local;").rows[0];
    create_keyspace(d);
    CHECK(select(d, "SELECT schema_version FROM system.local;").rows[0] != before);
}

TEST_CASE("Built-in keyspaces cannot be changed", "[cql.engine][schema]") {
    Database d;
    CHECK(failure_of(d, "CREATE TABLE system_schema.mine (k int PRIMARY KEY);").message == "system_schema keyspace is not user-modifiable.");
    CHECK(failure_of(d, "INSERT INTO system_schema.keyspaces (keyspace_name, durable_writes) VALUES ('x', true);").message == "system_schema keyspace is not user-modifiable.");
    CHECK(failure_of(d, "DROP KEYSPACE system;").message == "system keyspace is not user-modifiable.");
    CHECK(failure_of(d, "CREATE KEYSPACE system_auth;").message == "System keyspace 'system_auth' is not user-modifiable");
    exec(d, "USE system_views;");
}

TEST_CASE("ALTER TABLE RENAME renames a primary key column", "[cql.engine][schema]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (p int, c int, v text, PRIMARY KEY (p, c));");
    exec(d, "INSERT INTO ks.t (p, c, v) VALUES (1, 2, 'x');");
    exec(d, "ALTER TABLE ks.t RENAME c TO cc;");
    CHECK(failure_of(d, "ALTER TABLE ks.t RENAME v TO w;").message == "Cannot rename non PRIMARY KEY column v");
    CHECK(failure_of(d, "ALTER TABLE ks.t RENAME p TO v;").message == "Cannot rename column p to v in table ks.t; another column of that name already exist");
    CHECK(failure_of(d, "ALTER TABLE ks.t RENAME missing TO m;").message == "Cannot rename unknown column missing in table ks.t");
    reopen(d);
    auto rows = select(d, "SELECT cc, v FROM ks.t WHERE p = 1 AND cc = 2;");
    REQUIRE(rows.rows.length == 1);
    CHECK(rows.rows[0] == "2, x");
}

TEST_CASE("A dropped column's cells are gone, static ones included", "[cql.engine][schema]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (p int, c int, s text static, v int, PRIMARY KEY (p, c));");
    exec(d, "INSERT INTO ks.t (p, c, s, v) VALUES (1, 1, 'old', 5);");
    exec(d, "ALTER TABLE ks.t DROP s;");
    exec(d, "ALTER TABLE ks.t DROP v;");

    auto dropped = select(d, "SELECT column_name, kind, type FROM system_schema.dropped_columns WHERE keyspace_name = 'ks' AND table_name = 't';");
    CHECK(contains(dropped.rows, String8("s, static, text")));
    CHECK(contains(dropped.rows, String8("v, regular, int")));

    // @note a column may come back with its old type, and holds none of its old cells
    CHECK(failure_of(d, "ALTER TABLE ks.t ADD v text;").message == "Cannot add a column 'v' of type text, incompatible with previously dropped column 'v' of type int");
    exec(d, "ALTER TABLE ks.t ADD s text static;");
    exec(d, "ALTER TABLE ks.t ADD v int;");
    reopen(d);
    auto rows = select(d, "SELECT c, s, v FROM ks.t WHERE p = 1;");
    REQUIRE(rows.rows.length == 1);
    CHECK(rows.rows[0] == "1, null, null");
}

TEST_CASE("Table definitions are checked as Cassandra checks them", "[cql.engine][schema]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE KEYSPACE other;");
    exec(d, "CREATE TYPE other.u (x int);");
    CHECK(failure_of(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v frozen<other.u>);").message == "Statement on keyspace ks cannot refer to a user type in keyspace other; user types can only be used in the keyspace they are defined in");
    CHECK(failure_of(d, "CREATE TABLE ks.t (k list<int> PRIMARY KEY);").message == "Invalid non-frozen collection type for PRIMARY KEY component k");
    CHECK(failure_of(d, "CREATE TABLE ks.t (k int, c set<int>, PRIMARY KEY (k, c));").message == "Invalid non-frozen collection type for PRIMARY KEY component c");
    CHECK(failure_of(d, "CREATE TABLE ks.t (k int PRIMARY KEY) WITH gc_grace_seconds = -1;").message == "gc_grace_seconds must be greater than or equal to 0 (got -1)");
    CHECK(failure_of(d, "CREATE TABLE ks.t (k int PRIMARY KEY) WITH replicate_on_write = true;").message == "Unknown property 'replicate_on_write'");
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v int) WITH default_time_to_live = 100;");
    CHECK(failure_of(d, "ALTER TABLE ks.t WITH id = 5a1c395e-b41f-11e5-9f22-ba0be0483c18;").message == "Cannot alter table id.");
    exec(d, "ALTER TABLE ks.t WITH default_time_to_live = 0 AND comment = 'c';");
    auto options = select(d, "SELECT comment, default_time_to_live FROM system_schema.tables WHERE keyspace_name = 'ks' AND table_name = 't';");
    REQUIRE(options.rows.length == 1);
    CHECK(options.rows[0] == "c, 0");

    exec(d, "CREATE TABLE ks.uncompressed (k int PRIMARY KEY) WITH compression = {};");
    auto compression = select(d, "SELECT compression FROM system_schema.tables WHERE keyspace_name = 'ks' AND table_name = 'uncompressed';");
    REQUIRE(compression.rows.length == 1);
    CHECK(compression.rows[0] == "{enabled: false}");
}

TEST_CASE("A user type is frozen where Cassandra freezes it", "[cql.engine][schema]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TYPE ks.u (x int);");
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, a u, b frozen<u>, c list<frozen<u>>, d frozen<list<u>>, e tuple<u>);");
    auto columns = select(d, "SELECT column_name, type FROM system_schema.columns WHERE keyspace_name = 'ks' AND table_name = 't';");
    CHECK(contains(columns.rows, String8("a, u")));
    CHECK(contains(columns.rows, String8("b, frozen<u>")));
    CHECK(contains(columns.rows, String8("c, list<frozen<u>>")));
    CHECK(contains(columns.rows, String8("d, frozen<list<frozen<u>>>")));
    CHECK(contains(columns.rows, String8("e, frozen<tuple<frozen<u>>>")));
    reopen(d);
    CHECK(contains(select(d, "SELECT column_name, type FROM system_schema.columns WHERE keyspace_name = 'ks' AND table_name = 't';").rows, String8("a, u")));
    exec(d, "INSERT INTO ks.t (k, a) VALUES (1, {x: 2});");
    CHECK(select(d, "SELECT a FROM ks.t WHERE k = 1;").rows[0] == "{x: 2}");

    CHECK(failure_of(d, "CREATE TABLE ks.l (k int PRIMARY KEY, v list<u>);").message == "Non-frozen UDTs are not allowed inside collections: list<ks.u>");
    CHECK(failure_of(d, "CREATE TABLE ks.m (k int PRIMARY KEY, v map<int, u>);").message == "Non-frozen UDTs are not allowed inside collections: map<int, ks.u>");
    CHECK(failure_of(d, "CREATE TYPE ks.outer (inner u);").message == "A user type cannot contain non-frozen UDTs");
    exec(d, "CREATE TYPE ks.outer (inner frozen<u>);");
    CHECK(select(d, "SELECT field_types FROM system_schema.types WHERE keyspace_name = 'ks' AND type_name = 'outer';").rows[0] == "[frozen<u>]");
}

TEST_CASE("A vector literal must have the vector's dimension", "[cql.engine][schema]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY, v vector<int, 2>, w vector<text, 2>);");
    CHECK(failure_of(d, "INSERT INTO ks.t (k, v) VALUES (0, [1, 2, 3]);").message == "Invalid vector literal for v of type vector<int, 2>");
    CHECK(failure_of(d, "INSERT INTO ks.t (k, w) VALUES (0, ['a']);").message == "Invalid vector literal for w of type vector<text, 2>");
    exec(d, "INSERT INTO ks.t (k, v, w) VALUES (0, [1, 2], ['a', 'b']);");
    auto rows = select(d, "SELECT v, w FROM ks.t WHERE k = 0;");
    REQUIRE(rows.rows.length == 1);
    CHECK(rows.rows[0] == "[1, 2], [a, b]");
}

TEST_CASE("A table id given at creation is kept", "[cql.engine][schema]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY) WITH id = 5a1c395e-b41f-11e5-9f22-ba0be0483c18;");
    auto id = select(d, "SELECT id FROM system_schema.tables WHERE keyspace_name = 'ks' AND table_name = 't';");
    REQUIRE(id.rows.length == 1);
    CHECK(id.rows[0] == "5a1c395e-b41f-11e5-9f22-ba0be0483c18");
}

TEST_CASE("Tables of the same name in different keyspaces are separate", "[cql.engine][schema]") {
    Database d;
    exec(d, "CREATE KEYSPACE a WITH replication = {'class': 'SimpleStrategy', 'replication_factor': '3'};");
    exec(d, "CREATE KEYSPACE b WITH replication = {'class': 'SimpleStrategy', 'replication_factor': '1'};");
    exec(d, "CREATE TABLE a.test (k int PRIMARY KEY, v int);");
    exec(d, "CREATE TABLE b.test (k int PRIMARY KEY, v int);");
    exec(d, "INSERT INTO b.test (k, v) VALUES (1, 2);");
    CHECK(select(d, "SELECT * FROM a.test;").rows.length == 0);
    reopen(d);
    CHECK(select(d, "SELECT v FROM b.test;").rows.length == 1);
}

TEST_CASE("A table whose schema rows span many pages loads", "[cql.engine][schema]") {
    Database    d;
    AutoString8 create{"CREATE TABLE ks.wide (zz int PRIMARY KEY"};
    AutoString8 insert{"INSERT INTO ks.wide (zz"};
    AutoString8 values{") VALUES (0"};
    for (char collection : {'a', 'b', 'c', 'd'}) {
        for (char i = 'a'; i <= 's'; i++) {
            char name[] = {collection, '_', i, '\0'};
            create      = create + ", " + String8(name) + " list<int>";
            insert      = insert + ", " + String8(name);
            values      = values + ", [1]";
        }
    }
    create_keyspace(d);
    exec(d, create + ");");
    exec(d, insert + values + ");");
    CHECK(select(d, "SELECT a_a, d_s FROM ks.wide WHERE zz = 0;").rows[0] == "[1], [1]");
    reopen(d);
    CHECK(select(d, "SELECT a_a, d_s FROM ks.wide WHERE zz = 0;").rows[0] == "[1], [1]");
}

TEST_CASE("Changing one table leaves the rest of its keyspace intact", "[cql.engine][schema]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.a (k int PRIMARY KEY, v int);");
    exec(d, "CREATE TABLE ks.b (k int PRIMARY KEY, v int);");
    exec(d, "INSERT INTO ks.a (k, v) VALUES (1, 1);");
    exec(d, "INSERT INTO ks.b (k, v) VALUES (1, 2);");
    exec(d, "ALTER TABLE ks.a ADD w int;");
    exec(d, "DROP TABLE ks.b;");
    exec(d, "CREATE TABLE ks.b (k int PRIMARY KEY, x text);");
    CHECK(select(d, "SELECT * FROM ks.b;").rows.length == 0);
    auto a = select(d, "SELECT k, v, w FROM ks.a;");
    REQUIRE(a.rows.length == 1);
    CHECK(a.rows[0] == "1, 1, null");
}

TEST_CASE("Table options are checked as Cassandra checks them", "[cql.engine][schema]") {
    Database d;
    create_keyspace(d);
    const char* const invalid[] = {
        "caching = {'nope': 'ALL'}",
        "caching = {'keys': 'x'}",
        "caching = {'keys': '10'}",
        "compaction = {'min_threshold': 4}",
        "compaction = {'class': 'NopeStrategy'}",
        "compaction = {'class': 'SizeTieredCompactionStrategy', 'bad': 1}",
        "compression = {'class': 'NopeCompressor'}",
    };
    for (const char* option : invalid) {
        INFO(option);
        CHECK(failure_of(d, "CREATE TABLE ks.t (k int PRIMARY KEY) WITH "_as + option + ";").kind == engine::FailureKind::ConfigError);
    }
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY) WITH caching = {'keys': 'none'} AND compaction = {'class': 'LeveledCompactionStrategy', 'sstable_size_in_mb': 160};");
    CHECK(contains(select_text(d, "SELECT caching FROM system_schema.tables WHERE keyspace_name = 'ks' AND table_name = 't';"), "keys: NONE"));
}

TEST_CASE("PRIMARY KEY names each of its columns once", "[cql.engine][schema]") {
    Database d;
    create_keyspace(d);
    CHECK(failure_of(d, "CREATE TABLE ks.t (a int, PRIMARY KEY (a, z));").message == "Unknown column 'z' referenced in PRIMARY KEY clause for table 't'");
    CHECK(failure_of(d, "CREATE TABLE ks.t (a int, PRIMARY KEY (a, a));").message == "Duplicate column 'a' in PRIMARY KEY clause for table 't'");
}

TEST_CASE("ALTER TABLE ADD takes a list of columns", "[cql.engine][schema]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int PRIMARY KEY);");
    exec(d, "ALTER TABLE ks.t ADD (a int, b text);");
    exec(d, "INSERT INTO ks.t (k, a, b) VALUES (0, 1, 'x');");
    CHECK(select_text(d, "SELECT a, b FROM ks.t;") == "1, x");
    CHECK(failure_of(d, "ALTER TABLE ks.t ADD (c int, c int);").kind == engine::FailureKind::Invalid);
    CHECK(failure_of(d, "ALTER TABLE ks.t ADD a int;").message == "Column with name 'a' already exists");
}

TEST_CASE("User type names are checked as Cassandra checks them", "[cql.engine][schema]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TYPE ks.u (a int);");
    CHECK(failure_of(d, "CREATE TYPE ks.u (a int);").message == "A user type with name 'u' already exists");
    CHECK(failure_of(d, "CREATE TYPE ks.byte (a int);").kind == engine::FailureKind::SyntaxError);
}
