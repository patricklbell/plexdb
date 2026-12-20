module;
#include <catch2/catch_test_macros.hpp>
#include <coroutine>
#include <new>

module cql.test.engine_helpers;

import plexdb.coroutine;
import plexdb.pager.types;
import plexdb.test.pager_helpers;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.column_types;
import cql.language.column_value;
import cql.parsers;

using namespace cql::column_types;

namespace cql::test {
    static void collect_begin(void* context, const engine::ResultSpec& spec) {
        auto& rows = *static_cast<CollectedRows*>(context);
        rows.begins += 1;
        clear(rows.columns);
        for (const auto& column : spec.columns) {
            push_back(rows.columns, column);
        }
    }

    static void collect_row(void* context, TArrayView<const ColumnValue> values) {
        auto&       rows = *static_cast<CollectedRows*>(context);
        AutoString8 text{""};
        String8     separator = "";
        for (U64 i = 0; i < values.length; i++) {
            text      = text + separator + to_str(values[i], rows.columns[i].type);
            separator = ", ";
        }
        push_back(rows.rows, move(text));
    }

    engine::RowSink collect_rows(CollectedRows& rows) {
        return {.context = &rows, .begin = collect_begin, .row = collect_row};
    }

    static void ignore_begin(void*, const engine::ResultSpec&) {
    }
    static void ignore_row(void*, TArrayView<const ColumnValue>) {
    }

    engine::RowSink discard_rows() {
        return {.context = nullptr, .begin = ignore_begin, .row = ignore_row};
    }

    static void load(Database& d) {
        d.database = engine::Database{.pager = &d.pager, .schemas = {}, .node = {}, .timestamp_clock = {}};
        run_test_task(engine::load_schema(d.database));
    }

    static void unload(Database& d) {
        d.database = engine::Database{};
    }

    Database::Database() {
        run_test_task(create_test_pager(pager, static_cast<os::Handle>(db), static_cast<os::Handle>(wal), 4_kb));
        run_test_task(engine::create_database(pager));
        load(*this);
    }

    Database::~Database() {
        unload(*this);
        run_test_task(close_test_pager(pager));
    }

    void reopen(Database& d) {
        unload(d);
        run_test_task(close_test_pager(d.pager));
        d.pager.~Pager();
        new (&d.pager) Pager{};
        run_test_task(open_test_pager(d.pager, static_cast<os::Handle>(d.db), static_cast<os::Handle>(d.wal)));
        load(d);
    }

    static coroutine::Task<engine::ExecutionResult> execute(Database* d, String8 cql, engine::RowSink sink, Optional<String8> user) {
        auto pr = parsers::parse(cql);
        if (!pr.statement) {
            co_return engine::Failure{.kind = engine::FailureKind::SyntaxError, .message = AutoString8(cql)};
        }
        co_return co_await engine::execute(d->database, *pr.statement, "", sink, engine::RequestOptions{.timestamp_us = {}, .user = user});
    }

    engine::ExecutionResult run(Database& d, String8 cql, engine::RowSink sink) {
        return run_test_task(execute(&d, cql, sink, {}));
    }

    engine::ExecutionResult run_as(Database& d, String8 user, String8 cql, engine::RowSink sink) {
        return run_test_task(execute(&d, cql, sink, user));
    }

    void exec(Database& d, String8 cql) {
        INFO(cql);
        auto result = run(d, cql, discard_rows());
        if (type_matches_tag<engine::Failure>(result)) {
            FAIL(get<engine::Failure>(result).message);
        }
    }

    CollectedRows select(Database& d, String8 cql) {
        INFO(cql);
        CollectedRows rows;
        auto          result = run(d, cql, collect_rows(rows));
        if (type_matches_tag<engine::Failure>(result)) {
            FAIL(get<engine::Failure>(result).message);
        }
        REQUIRE(type_matches_tag<engine::Rows>(result));
        CHECK(rows.begins == 1);
        CHECK(get<engine::Rows>(result).count == rows.rows.length);
        return rows;
    }
}
