module;
#include <coroutine>

export module cql.test.engine_helpers;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.os;
import plexdb.pager;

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

    // A database on temporary files, with its catalog loaded.
    struct Database {
        os::File         db{os::file_tmp()};
        os::File         wal{os::file_tmp()};
        Pager            pager;
        engine::Database database = {};

        Database();
        ~Database();
    };

    // Closes the database and opens it again from its files, as a restart would.
    void reopen(Database& d);

    engine::ExecutionResult run(Database& d, String8 cql, engine::RowSink sink);
    // As a client logged in as the role `user`.
    engine::ExecutionResult run_as(Database& d, String8 user, String8 cql, engine::RowSink sink);
    // Requires the statement to succeed.
    void exec(Database& d, String8 cql);
    // Requires the statement to return rows.
    CollectedRows select(Database& d, String8 cql);

    // One page of a SELECT's rows, starting where `page.state` says.
    engine::ExecutionResult run_page(Database& d, String8 cql, engine::PageRequest page, engine::RowSink sink);

    // Every row of a SELECT, read `page_size` rows at a time; requires every page to succeed.
    struct PagedRows {
        DynamicArray<AutoString8> rows;
        DynamicArray<U64>         page_lengths;
    };
    PagedRows select_pages(Database& d, String8 cql, U64 page_size);
}
