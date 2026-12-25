module;
#include <coroutine>

export module cql.engine;

export import cql.engine.database;
export import cql.engine.result;
export import cql.engine.row_sink;
export import cql.engine.execute.paging;
export import cql.engine.tracing;

import cql.language.statements;

import plexdb.base;
import plexdb.coroutine;

using namespace plexdb;

export namespace cql::engine {
    struct RequestOptions {
        Optional<S64> timestamp_us;
        // empty while authentication is off, only role statements are then rejected
        Optional<String8> user;
        PageRequest       page = {};
    };

    // @note USE returns the new keyspace in KeyspaceSet
    coroutine::Task<ExecutionResult> execute(
        Database& database, const Statement& statement, String8 keyspace, RowSink sink, RequestOptions options = {}
    );

    // whether `role` may log in with `password`
    coroutine::Task<bool> authenticate(Database& database, String8 role, String8 password);

    // creates `role` as a superuser that logs in with `password`, unless a role of that name exists
    coroutine::Task<void> create_superuser_if_missing(Database& database, String8 role, String8 password);
}
