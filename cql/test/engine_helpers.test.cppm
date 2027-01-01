module;
#include <coroutine>

export module cql.test.engine_helpers;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.os;
import plexdb.pager;
import plexdb.test.pager_helpers;
import plexdb.test.sim_disk;
import plexdb.test.sim_io;

import cql.engine;
import cql.language.statements;
import cql.prepared;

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

    // the columns' names, joined by ", "
    AutoString8 column_names(const CollectedRows& rows);

    // A database on a simulated disk, with its catalog loaded.
    struct Database {
        SimStorage       storage;
        os::Handle       db  = sim_file(storage.disk, "db");
        os::Handle       wal = sim_file(storage.disk, "wal");
        Pager            pager;
        engine::Database database = {};

        explicit Database(const pager::Config& config = TEST_PAGER_CONFIG);
        ~Database();
    };

    // Closes the database and opens it again from its files, as a restart would.
    void reopen(Database& d);

    // parses and runs one statement. A statement that does not parse fails with a SyntaxError
    coroutine::Task<engine::ExecutionResult> execute(engine::Database& database, String8 cql, engine::RowSink sink, engine::RequestOptions options = {});
    bool                                     succeeded(const engine::ExecutionResult& result);

    // these run one statement to completion, as the role `user`, or without a login when it is empty
    engine::ExecutionResult run(Database& d, String8 cql, engine::RowSink sink, String8 user = "");
    // Requires the statement to succeed.
    void exec(Database& d, String8 cql, String8 user = "");
    // requires the statement to fail
    engine::Failure failure_of(Database& d, String8 cql, String8 user = "");
    // Requires the statement to return rows.
    CollectedRows select(Database& d, String8 cql, String8 user = "");
    // the rows `select` returns, joined by " | "
    AutoString8 select_text(Database& d, String8 cql, String8 user = "");

    // prepares the statement, unless `cache` holds it, and runs it with `values`
    engine::ExecutionResult run_prepared(Database& d, prepared::PreparedCache& cache, String8 cql, const DynamicArray<Term>& values, engine::RowSink sink);
    // runs a statement that is already prepared, as a request does that found it in the cache
    engine::ExecutionResult run_prepared(Database& d, const prepared::PreparedStatement& prepared, const DynamicArray<Term>& values, engine::RowSink sink);

    // creates the keyspace `ks`
    void create_keyspace(Database& d);

    // one page of a SELECT's rows, starting where `page.state` says
    engine::ExecutionResult run_page(Database& d, String8 cql, engine::PageRequest page, engine::RowSink sink);

    // every row of a SELECT, read `page_size` rows at a time; requires every page to succeed
    struct PagedRows {
        DynamicArray<AutoString8> rows;
        DynamicArray<U64>         page_lengths;
    };
    PagedRows select_pages(Database& d, String8 cql, U64 page_size);
}
