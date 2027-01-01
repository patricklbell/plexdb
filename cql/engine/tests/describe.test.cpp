#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.tagged_union;

import cql.column_types;
import cql.engine;
import cql.test.engine_helpers;

using namespace plexdb;
using namespace cql;
using namespace cql::test;

namespace {
    // one text column of what a DESCRIBE returns
    DynamicArray<AutoString8> text_column(Database& d, String8 describe, U64 column) {
        struct Column {
            U64                       index;
            DynamicArray<AutoString8> texts;
        };
        Column          out{.index = column, .texts = {}};
        engine::RowSink sink = discard_rows();
        sink.context         = &out;
        sink.row             = [](void* context, TArrayView<const engine::ResultValue> values) {
            Column& target = *static_cast<Column*>(context);
            push_back(target.texts, get<AutoString8>(*values[target.index].value));
        };
        engine::ExecutionResult result = run(d, describe, sink);
        REQUIRE(succeeded(result));
        return move(out.texts);
    }

    DynamicArray<AutoString8> create_statements(Database& d, String8 describe) {
        return text_column(d, describe, 3);
    }

    // an element that takes several statements has one after another, each on lines of its own
    void exec_each(Database& d, String8 statements) {
        U64 start = 0;
        for (U64 i = 0; i < statements.length; i++) {
            if (statements.data[i] == ';' && (i + 1 == statements.length || statements.data[i + 1] == '\n')) {
                exec(d, slice(statements, start, i + 1));
                start = i + 1;
            }
        }
    }

    // types that need others, quoted names, options and every index target
    void create_varied_keyspace(Database& d) {
        exec(d, "CREATE KEYSPACE \"Ks\" WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1} AND durable_writes = false;");
        exec(d, "CREATE TYPE \"Ks\".z (n int);");
        exec(d, "CREATE TYPE \"Ks\".a (inner_z frozen<z>, \"Odd name\" text);");
        exec(
            d,
            "CREATE TABLE \"Ks\".t (k int, k2 int, c int, \"D\" text, s text static, v int, m map<text, int>, fl frozen<list<int>>, u a, "
            "PRIMARY KEY ((k, k2), c, \"D\")) WITH CLUSTERING ORDER BY (c DESC, \"D\" ASC) AND comment = 'it''s' AND gc_grace_seconds = 5;"
        );
        exec(d, "CREATE INDEX by_v ON \"Ks\".t (v);");
        exec(d, "CREATE INDEX by_key ON \"Ks\".t (keys(m));");
        exec(d, "CREATE INDEX by_list ON \"Ks\".t (full(fl));");
        exec(d, "CREATE TABLE \"Ks\".simple (k int PRIMARY KEY, gone text, back int);");
        exec(d, "ALTER TABLE \"Ks\".simple DROP gone;");
        exec(d, "ALTER TABLE \"Ks\".simple DROP back;");
        exec(d, "ALTER TABLE \"Ks\".simple ADD back int;");
    }
}

TEST_CASE("describe gives the statements that create a schema again", "[cql.engine][describe]") {
    Database d;
    create_varied_keyspace(d);

    SECTION("elements come in the order they can be created") {
        CHECK(column_names(select(d, "DESCRIBE KEYSPACE \"Ks\";")) == "keyspace_name, type, name, create_statement");
        CHECK(join(text_column(d, "DESCRIBE KEYSPACE \"Ks\";", 2), " ") == "\"Ks\" z a simple t by_key by_list by_v");
    }

    SECTION("each statement is spelled in full") {
        CHECK(create_statements(d, "DESC ONLY KEYSPACE \"Ks\"")[0] == "CREATE KEYSPACE \"Ks\" WITH replication = {'class': 'SimpleStrategy', 'replication_factor': '1'} AND durable_writes = false;");
        CHECK(create_statements(d, "DESC TYPE \"Ks\".a")[0] == "CREATE TYPE \"Ks\".a (\n    inner_z frozen<z>,\n    \"Odd name\" text\n);");
        CHECK(create_statements(d, "DESC INDEX \"Ks\".by_key")[0] == "CREATE INDEX by_key ON \"Ks\".t (keys(m));");

        AutoString8 table = create_statements(d, "DESC TABLE \"Ks\".t")[0];
        CHECK(starts_with(
            table, "CREATE TABLE \"Ks\".t (\n    k int,\n    k2 int,\n    c int,\n    \"D\" text,\n    s text static,\n    fl frozen<list<int>>,\n"
                   "    v int,\n    m map<text, int>,\n    u a,\n    PRIMARY KEY ((k, k2), c, \"D\")\n) WITH CLUSTERING ORDER BY (c DESC, \"D\" ASC)\n    AND "
        ));
        CHECK(contains(table, "\n    AND comment = 'it''s'\n"));
        CHECK(contains(table, "\n    AND gc_grace_seconds = 5\n"));
        CHECK(starts_with(create_statements(d, "DESC TABLE \"Ks\".simple")[0], "CREATE TABLE \"Ks\".simple (\n    k int PRIMARY KEY,\n    back int\n) WITH "));
    }

    SECTION("running them gives the same schema") {
        for (const char* describe : {"DESCRIBE KEYSPACE \"Ks\"", "DESCRIBE KEYSPACE \"Ks\" WITH INTERNALS"}) {
            DynamicArray<AutoString8> before = create_statements(d, describe);
            exec(d, "DROP KEYSPACE \"Ks\";");
            for (const AutoString8& element : before) {
                exec_each(d, element);
            }
            DynamicArray<AutoString8> after = create_statements(d, describe);
            REQUIRE(after.length == before.length);
            for (U64 i = 0; i < before.length; i++) {
                CHECK(after[i] == before[i]);
            }
        }
    }

    SECTION("internals include the id and dropped columns") {
        AutoString8 table = create_statements(d, "DESCRIBE TABLE \"Ks\".simple WITH INTERNALS")[0];
        CHECK(contains(table, "\n    gone text\n) WITH ID = "));
        CHECK(contains(table, ";\nALTER TABLE \"Ks\".simple DROP gone USING TIMESTAMP "));
        CHECK(contains(table, ";\nALTER TABLE \"Ks\".simple ADD back int;"));
    }
}

TEST_CASE("describe lists names", "[cql.engine][describe]") {
    Database d;
    create_varied_keyspace(d);

    CHECK(starts_with(select_text(d, "DESCRIBE KEYSPACES"), "\"Ks\", keyspace, \"Ks\" | system, keyspace, system | "));
    CHECK(starts_with(select_text(d, "describe tables"), "\"Ks\", table, simple | \"Ks\", table, t | system, table, "));
    CHECK(select_text(d, "DESCRIBE TYPES") == "\"Ks\", type, a | \"Ks\", type, z");
    CHECK(select_text(d, "DESCRIBE FUNCTIONS") == "");
    CHECK(select_text(d, "DESCRIBE CLUSTER") == "cql, Murmur3Partitioner, SimpleSnitch");
    CHECK(select(d, "DESCRIBE SCHEMA").rows.length == 8);
    CHECK(select(d, "DESCRIBE FULL SCHEMA").rows.length > 8);
}

TEST_CASE("describe finds an element by its name alone", "[cql.engine][describe]") {
    Database d;
    create_varied_keyspace(d);

    CHECK(select(d, "DESCRIBE \"Ks\"").rows.length == 8);
    CHECK(select(d, "DESCRIBE \"Ks\".t").rows.length == 4);
    CHECK(select(d, "DESCRIBE \"Ks\".by_v").rows.length == 1);

    CHECK(failure_of(d, "DESCRIBE ks").message == "'ks' not found in keyspaces");
    CHECK(failure_of(d, "DESCRIBE \"Ks\".nope").message == "'nope' not found in keyspace 'Ks'");
    CHECK(failure_of(d, "DESCRIBE TABLE \"Ks\".nope").message == "Table 'nope' not found in keyspace 'Ks'");
    CHECK(failure_of(d, "DESCRIBE TYPE \"Ks\".nope").message == "User defined type 'nope' not found in 'Ks'");
    CHECK(failure_of(d, "DESCRIBE INDEX \"Ks\".nope").message == "Table for existing index 'nope' not found in 'Ks'");
    CHECK(failure_of(d, "DESCRIBE MATERIALIZED VIEW \"Ks\".nope").message == "Materialized view 'nope' not found in 'Ks'");
    CHECK(failure_of(d, "DESCRIBE KEYSPACE").message == "No keyspace specified and no current keyspace");
    CHECK(failure_of(d, "DESCRIBE TABLE t").message == "No keyspace specified and no current keyspace");
}

TEST_CASE("describe needs to be told what", "[cql.engine][describe]") {
    Database d;
    for (const char* describe : {"DESCRIBE", "DESCRIBE TABLE", "DESCRIBE KEYSPACES x", "DESCRIBE ONLY TABLE t", "DESCRIBE KEYSPACE a.b"}) {
        CHECK(failure_of(d, describe).kind == engine::FailureKind::SyntaxError);
    }
}

TEST_CASE("describe marks a virtual table as one no statement creates", "[cql.engine][describe]") {
    Database d;
    CHECK(starts_with(create_statements(d, "DESCRIBE TABLE system_views.settings")[0], "/*\nWarning: Table system_views.settings is a virtual table and cannot be recreated with CQL.\n"));
    CHECK(starts_with(create_statements(d, "DESCRIBE TABLE system.local")[0], "CREATE TABLE system.local (\n    key text PRIMARY KEY,\n"));
}
