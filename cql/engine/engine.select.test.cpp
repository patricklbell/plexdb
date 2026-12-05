#include <catch2/catch_test_macros.hpp>
#include <coroutine>

import plexdb.base;
import plexdb.os;
import plexdb.pager;
import plexdb.pager.types;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.test.pager_helpers;

import cql.engine;
import cql.parsers;
import cql.test.engine_helpers;

using namespace plexdb;
using namespace cql;

namespace {
    coroutine::Task<engine::ExecutionResult> execute(engine::ShardStorage* shard, engine::Catalog* catalog, String8 cql, engine::RowSink sink) {
        auto pr = parsers::parse(cql);
        if (!pr.statement) {
            co_return engine::create_invalid(AutoString8("parse failed"));
        }
        co_return co_await engine::execute(*shard, *catalog, *pr.statement, "", sink);
    }

    struct Database {
        os::File             db{os::file_tmp()};
        os::File             wal{os::file_tmp()};
        Pager                pager;
        engine::Catalog*     catalog = nullptr;
        engine::ShardStorage shard{};

        Database() {
            run_test_task(create_test_pager(pager, static_cast<os::Handle>(db), static_cast<os::Handle>(wal), 4_kb));
            run_test_task(engine::create_database(pager));
            // @note heap: the prepared cache is large for a stack
            catalog = new (os::allocate_zero(sizeof(engine::Catalog))) engine::Catalog{};
            shard   = engine::ShardStorage{.pager = &pager, .virtual_tables = {}};
            run_test_task(engine::load_catalog(*catalog, pager));
        }

        ~Database() {
            catalog->~Catalog();
            os::deallocate(catalog);
            run_test_task(destroy_test_pager(pager));
        }
    };

    void exec(Database& d, String8 cql) {
        INFO(cql);
        auto result = run_test_task(execute(&d.shard, d.catalog, cql, test::discard_rows()));
        REQUIRE(!type_matches_tag<engine::Failure>(result));
    }

    test::CollectedRows select(Database& d, String8 cql) {
        INFO(cql);
        test::CollectedRows rows;
        auto                result = run_test_task(execute(&d.shard, d.catalog, cql, test::collect_rows(rows)));
        if (type_matches_tag<engine::Failure>(result)) {
            FAIL(get<engine::Failure>(result).message);
        }
        REQUIRE(type_matches_tag<engine::Rows>(result));
        CHECK(rows.begins == 1);
        CHECK(get<engine::Rows>(result).count == rows.rows.length);
        return rows;
    }

    AutoString8 joined(const DynamicArray<AutoString8>& texts) {
        AutoString8 out{""};
        String8     separator = "";
        for (const auto& text : texts) {
            out       = out + separator + text;
            separator = " | ";
        }
        return out;
    }

    AutoString8 column_names(const test::CollectedRows& rows) {
        DynamicArray<AutoString8> names;
        for (const auto& column : rows.columns) {
            push_back(names, column.name);
        }
        return joined(names);
    }

    bool before(String8 a, String8 b) {
        for (U64 i = 0; i < a.length && i < b.length; i++) {
            if (a.data[i] != b.data[i]) {
                return a.data[i] < b.data[i];
            }
        }
        return a.length < b.length;
    }

    // Rows whose order the query does not define.
    AutoString8 unordered(const test::CollectedRows& rows) {
        DynamicArray<String8> texts;
        for (const auto& row : rows.rows) {
            push_back(texts, String8(row));
        }
        for (U64 i = 1; i < texts.length; i++) {
            for (U64 j = i; j > 0 && before(texts[j], texts[j - 1]); j--) {
                String8 t    = texts[j];
                texts[j]     = texts[j - 1];
                texts[j - 1] = t;
            }
        }
        AutoString8 out{""};
        String8     separator = "";
        for (const auto& text : texts) {
            out       = out + separator + text;
            separator = " | ";
        }
        return out;
    }

    void create_clustered(Database& d) {
        exec(d, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};");
        exec(d, "CREATE TABLE ks.t (k int, c int, v text, PRIMARY KEY (k, c));");
        exec(d, "INSERT INTO ks.t (k, c, v) VALUES (1, 1, 'a');");
        exec(d, "INSERT INTO ks.t (k, c, v) VALUES (1, 2, 'b');");
        exec(d, "INSERT INTO ks.t (k, c, v) VALUES (2, 1, 'c');");
        exec(d, "INSERT INTO ks.t (k, c, v) VALUES (2, 3, 'b');");
    }
}

TEST_CASE("select delivers a partition's rows in clustering order", "[cql][engine][select]") {
    Database d;
    create_clustered(d);

    auto rows = select(d, "SELECT * FROM ks.t WHERE k = 1;");
    CHECK(column_names(rows) == "k | c | v");
    CHECK(joined(rows.rows) == "1, 1, a | 1, 2, b");

    rows = select(d, "SELECT v FROM ks.t WHERE k = 2 AND c > 1;");
    CHECK(column_names(rows) == "v");
    CHECK(joined(rows.rows) == "b");
}

TEST_CASE("select with no matching rows still describes its columns", "[cql][engine][select]") {
    Database d;
    create_clustered(d);

    auto rows = select(d, "SELECT k, v FROM ks.t WHERE k = 9;");
    CHECK(column_names(rows) == "k | v");
    CHECK(rows.rows.length == 0);
}

TEST_CASE("select reads only the partitions listed by IN", "[cql][engine][select]") {
    Database d;
    create_clustered(d);
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES (3, 1, 'z');");

    CHECK(unordered(select(d, "SELECT k, c FROM ks.t WHERE k IN (2, 1);")) == "1, 1 | 1, 2 | 2, 1 | 2, 3");
    CHECK(joined(select(d, "SELECT k, c FROM ks.t WHERE k IN (2, 1) ORDER BY c DESC;").rows) == "2, 3 | 1, 2 | 2, 1 | 1, 1");
    CHECK(joined(select(d, "SELECT COUNT(*) FROM ks.t WHERE k IN (1, 2);").rows) == "4");
}

TEST_CASE("select counts rows under the aggregate's alias", "[cql][engine][select]") {
    Database d;
    create_clustered(d);

    auto rows = select(d, "SELECT COUNT(*) FROM ks.t;");
    CHECK(column_names(rows) == "count");
    CHECK(joined(rows.rows) == "4");

    rows = select(d, "SELECT COUNT(*) AS n FROM ks.t WHERE k = 1;");
    CHECK(column_names(rows) == "n");
    CHECK(joined(rows.rows) == "2");
}

TEST_CASE("select applies LIMIT and DISTINCT", "[cql][engine][select]") {
    Database d;
    create_clustered(d);

    CHECK(select(d, "SELECT * FROM ks.t LIMIT 3;").rows.length == 3);
    CHECK(joined(select(d, "SELECT * FROM ks.t WHERE k = 1 LIMIT 1;").rows) == "1, 1, a");
    CHECK(unordered(select(d, "SELECT DISTINCT k FROM ks.t;")) == "1 | 2");
}

TEST_CASE("select finds rows through a secondary index", "[cql][engine][select]") {
    Database d;
    create_clustered(d);
    exec(d, "CREATE INDEX ON ks.t (v);");

    CHECK(unordered(select(d, "SELECT k, c FROM ks.t WHERE v = 'b';")) == "1, 2 | 2, 3");
    CHECK(select(d, "SELECT k FROM ks.t WHERE v = 'none';").rows.length == 0);
}

TEST_CASE("select reads cell metadata through a secondary index", "[cql][engine][select]") {
    Database d;
    create_clustered(d);
    exec(d, "CREATE INDEX ON ks.t (v);");
    exec(d, "INSERT INTO ks.t (k, c, v) VALUES (4, 1, 'x') USING TTL 1000;");

    auto rows = select(d, "SELECT k, TTL(v) FROM ks.t WHERE v = 'x';");
    REQUIRE(rows.rows.length == 1);
    CHECK(rows.rows[0] != "4, null");

    rows = select(d, "SELECT TTL(v) FROM ks.t WHERE v = 'a';");
    CHECK(joined(rows.rows) == "null");
}

TEST_CASE("select over IN with ORDER BY keeps static-only partitions", "[cql][engine][select]") {
    Database d;
    exec(d, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};");
    exec(d, "CREATE TABLE ks.s (k int, c int, st text STATIC, v text, PRIMARY KEY (k, c));");
    exec(d, "INSERT INTO ks.s (k, c, st, v) VALUES (1, 1, 's1', 'a');");
    exec(d, "INSERT INTO ks.s (k, st) VALUES (2, 's2');");

    auto unsorted = select(d, "SELECT k, c, st FROM ks.s WHERE k IN (1, 2);");
    auto sorted   = select(d, "SELECT k, c, st FROM ks.s WHERE k IN (1, 2) ORDER BY c;");
    CHECK(unordered(unsorted) == "1, 1, s1 | 2, null, s2");
    CHECK(unordered(sorted) == unordered(unsorted));
}

TEST_CASE("select reads system tables", "[cql][engine][select]") {
    Database d;
    exec(d, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};");

    auto rows = select(d, "SELECT keyspace_name FROM system_schema.keyspaces;");
    CHECK(column_names(rows) == "keyspace_name");
    bool found = false;
    for (const auto& row : rows.rows) {
        found = found || row == "ks";
    }
    CHECK(found);
}
