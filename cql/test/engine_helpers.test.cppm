module;
#include <coroutine>

export module cql.test.engine_helpers;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.os;
import plexdb.pager;
import plexdb.test.pager_helpers;

import cql.engine;

using namespace plexdb;

export namespace cql::test {
    // A SELECT's result as delivered to its sink, each row rendered as its values joined by ", ".
    struct CollectedRows {
        U64                                begins = 0;
        DynamicArray<engine::ResultColumn> columns;
        DynamicArray<AutoString8>          rows;
        DynamicArray<AutoString8>          warnings = {};
    };

    engine::RowSink collect_rows(CollectedRows& rows);
    engine::RowSink discard_rows();

    // The columns' names, joined by ", ".
    AutoString8 column_names(const CollectedRows& rows);

    // A database on temporary files, with its catalog loaded.
    struct Database {
        os::File         db{os::file_tmp()};
        os::File         wal{os::file_tmp()};
        Pager            pager;
        engine::Database database = {};

        explicit Database(const pager::Config& config = TEST_PAGER_CONFIG);
        ~Database();
    };

    // Closes the database and opens it again from its files, as a restart would.
    void reopen(Database& d);

    // Parses and runs one statement. A statement that does not parse fails with a SyntaxError.
    coroutine::Task<engine::ExecutionResult> execute(engine::Database& database, String8 cql, engine::RowSink sink, engine::RequestOptions options = {});
    bool                                     succeeded(const engine::ExecutionResult& result);

    // These run one statement to completion, as the role `user`, or without a login when it is empty.
    engine::ExecutionResult run(Database& d, String8 cql, engine::RowSink sink, String8 user = "");
    // Requires the statement to succeed.
    void exec(Database& d, String8 cql, String8 user = "");
    // Requires the statement to fail.
    engine::Failure failure_of(Database& d, String8 cql, String8 user = "");
    // Requires the statement to return rows.
    CollectedRows select(Database& d, String8 cql, String8 user = "");
    // The rows `select` returns, joined by " | ".
    AutoString8 select_text(Database& d, String8 cql, String8 user = "");

    // Creates the keyspace `ks`.
    void create_keyspace(Database& d);

    // One page of a SELECT's rows, starting where `page.state` says.
    engine::ExecutionResult run_page(Database& d, String8 cql, engine::PageRequest page, engine::RowSink sink);

    // Every row of a SELECT, read `page_size` rows at a time; requires every page to succeed.
    struct PagedRows {
        DynamicArray<AutoString8> rows;
        DynamicArray<U64>         page_lengths;
    };
    PagedRows select_pages(Database& d, String8 cql, U64 page_size);
}
