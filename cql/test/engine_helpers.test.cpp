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
import cql.language.codec;
import cql.language.column_value;
import cql.language.types;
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

    static void collect_row(void* context, TArrayView<const engine::ResultValue> values) {
        auto&                     rows = *static_cast<CollectedRows*>(context);
        DynamicArray<AutoString8> texts;
        for (U64 i = 0; i < values.length; i++) {
            const type::Type& type  = rows.columns[i].type;
            ColumnValue       value = engine::value_of(values[i], type);
            if (values[i].value == nullptr) {
                DynamicArray<U8> sent, encoded;
                codec::append_value(sent, values[i].body);
                codec::append_value(encoded, value, type);
                CHECK(sent == encoded);
            }
            push_back(texts, to_str(value, type));
        }
        push_back(rows.rows, join(texts, ", "));
    }

    static void collect_warning(void* context, String8 message) {
        push_back(static_cast<CollectedRows*>(context)->warnings, AutoString8(message));
    }

    engine::RowSink collect_rows(CollectedRows& rows) {
        return {.context = &rows, .begin = collect_begin, .row = collect_row, .warn = collect_warning};
    }

    static void ignore_begin(void*, const engine::ResultSpec&) {
    }
    static void ignore_row(void*, TArrayView<const engine::ResultValue>) {
    }
    static void ignore_warning(void*, String8) {
    }

    engine::RowSink discard_rows() {
        return {.context = nullptr, .begin = ignore_begin, .row = ignore_row, .warn = ignore_warning};
    }

    AutoString8 column_names(const CollectedRows& rows) {
        DynamicArray<AutoString8> names;
        for (const auto& column : rows.columns) {
            push_back(names, column.name);
        }
        return join(names, ", ");
    }

    static void load(Database& d) {
        d.database = engine::Database{.pager = &d.pager, .schemas = {}, .roles = {}, .node = {}, .traces = {}, .worker = &d.worker};
        run_test_task(engine::load_database(d.database));
    }

    static void unload(Database& d) {
        d.database = engine::Database{};
    }

    Database::Database(const pager::Config& config) {
        storage.io.forgets = true;
        run_test_task(create_test_pager(pager, {.db = db, .wal = {wal}, .config = config}, storage.ctx));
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
        run_test_task(open_test_pager(d.pager, {.db = d.db, .wal = {d.wal}, .config = TEST_PAGER_CONFIG}, d.storage.ctx));
        load(d);
    }

    coroutine::Task<engine::ExecutionResult> execute(engine::Database& database, String8 cql, engine::RowSink sink, engine::RequestOptions options) {
        auto parsed = parsers::parse(cql);
        if (!parsed.statement) {
            co_return engine::Failure{.kind = engine::FailureKind::SyntaxError, .message = AutoString8("cannot parse: ") + cql};
        }
        co_return co_await engine::execute(database, {.statement = &*parsed.statement}, "", sink, options);
    }

    bool succeeded(const engine::ExecutionResult& result) {
        return !type_matches_tag<engine::Failure>(result);
    }

    engine::ExecutionResult run(Database& d, String8 cql, engine::RowSink sink, String8 user) {
        return run_test_task(execute(d.database, cql, sink, {.timestamp_us = {}, .user = user.length > 0 ? Optional<String8>{user} : Optional<String8>{}, .page = {}}));
    }

    engine::ExecutionResult run_prepared(Database& d, const prepared::PreparedStatement& prepared, const DynamicArray<Term>& values, engine::RowSink sink) {
        return run_test_task(engine::execute(d.database, {.statement = &prepared.statement, .plan = &prepared.plan, .values = values}, "", sink));
    }

    engine::ExecutionResult run_prepared(Database& d, prepared::PreparedCache& cache, String8 cql, const DynamicArray<Term>& values, engine::RowSink sink) {
        prepared::PrepareResult prepared = prepared::prepare(cache, d.database, cql, "");
        if (type_matches_tag<engine::Failure>(prepared)) {
            return move(get<engine::Failure>(prepared));
        }
        return run_prepared(d, *get<prepared::PreparedHandle>(prepared), values, sink);
    }

    engine::ExecutionResult run_page(Database& d, String8 cql, engine::PageRequest page, engine::RowSink sink) {
        return run_test_task(execute(d.database, cql, sink, {.timestamp_us = {}, .user = {}, .page = page}));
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

    static void require_success(const engine::ExecutionResult& result) {
        if (type_matches_tag<engine::Failure>(result)) {
            FAIL(get<engine::Failure>(result).message);
        }
    }

    void exec(Database& d, String8 cql, String8 user) {
        INFO(cql);
        require_success(run(d, cql, discard_rows(), user));
    }

    engine::Failure failure_of(Database& d, String8 cql, String8 user) {
        INFO(cql);
        engine::ExecutionResult result = run(d, cql, discard_rows(), user);
        REQUIRE(type_matches_tag<engine::Failure>(result));
        return move(get<engine::Failure>(result));
    }

    CollectedRows select(Database& d, String8 cql, String8 user) {
        INFO(cql);
        CollectedRows           rows;
        engine::ExecutionResult result = run(d, cql, collect_rows(rows), user);
        require_success(result);
        REQUIRE(type_matches_tag<engine::Rows>(result));
        CHECK(rows.begins == 1);
        CHECK(get<engine::Rows>(result).count == rows.rows.length);
        return rows;
    }

    AutoString8 select_text(Database& d, String8 cql, String8 user) {
        return join(select(d, cql, user).rows, " | ");
    }

    void create_keyspace(Database& d) {
        exec(d, "CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1};");
    }
}
