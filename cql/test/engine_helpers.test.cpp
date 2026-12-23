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

    static void collect_warning(void* context, String8 message) {
        push_back(static_cast<CollectedRows*>(context)->warnings, AutoString8(message));
    }

    engine::RowSink collect_rows(CollectedRows& rows) {
        return {.context = &rows, .begin = collect_begin, .row = collect_row, .warn = collect_warning};
    }

    static void ignore_begin(void*, const engine::ResultSpec&) {
    }
    static void ignore_row(void*, TArrayView<const ColumnValue>) {
    }

    engine::RowSink discard_rows() {
        return {.context = nullptr, .begin = ignore_begin, .row = ignore_row, .warn = nullptr};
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

    static coroutine::Task<engine::ExecutionResult> execute(Database* d, String8 cql, engine::RowSink sink, Optional<String8> user, engine::PageRequest page = {}) {
        auto pr = parsers::parse(cql);
        if (!pr.statement) {
            co_return engine::Failure{.kind = engine::FailureKind::SyntaxError, .message = AutoString8(cql)};
        }
        co_return co_await engine::execute(d->database, *pr.statement, "", sink, engine::RequestOptions{.timestamp_us = {}, .user = user, .page = page});
    }

    engine::ExecutionResult run(Database& d, String8 cql, engine::RowSink sink) {
        return run_test_task(execute(&d, cql, sink, {}));
    }

    engine::ExecutionResult run_as(Database& d, String8 user, String8 cql, engine::RowSink sink) {
        return run_test_task(execute(&d, cql, sink, user));
    }

    engine::ExecutionResult run_page(Database& d, String8 cql, engine::PageRequest page, engine::RowSink sink) {
        return run_test_task(execute(&d, cql, sink, {}, page));
    }

    PagedRows select_pages(Database& d, String8 cql, U64 page_size) {
        INFO(cql);
        PagedRows        out;
        DynamicArray<U8> state;
        do {
            CollectedRows page;
            auto          result = run_page(d, cql, {
                                                        .size = page_size, .state = {state.ptr, state.length}
            },
                                            collect_rows(page));
            if (type_matches_tag<engine::Failure>(result)) {
                FAIL(get<engine::Failure>(result).message);
            }
            REQUIRE(type_matches_tag<engine::Rows>(result));
            engine::Rows& rows = get<engine::Rows>(result);
            REQUIRE(rows.count == page.rows.length);
            CHECK(rows.count <= page_size);
            push_back(out.page_lengths, rows.count);
            for (AutoString8& row : page.rows) {
                push_back(out.rows, move(row));
            }
            state = move(rows.paging_state);
            REQUIRE(out.page_lengths.length <= 100000);
        } while (state.length > 0);
        return out;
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
