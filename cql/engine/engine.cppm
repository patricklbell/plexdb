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
        Optional<S64>     timestamp_us;
        Optional<String8> user;      // the role the client logged in as; absent while authentication is off, which permits every statement but those about roles
        PageRequest       page = {}; // which page of a SELECT's rows to return
    };

    // `keyspace` resolves unqualified names. USE returns the new keyspace in KeyspaceSet.
    coroutine::Task<ExecutionResult> execute(Database& database, const Statement& statement, String8 keyspace, RowSink sink, RequestOptions options = {});

    // Whether `role` may log in with `password`.
    coroutine::Task<bool> authenticate(Database& database, String8 role, String8 password);

    // Creates `role` as a superuser that logs in with `password`, unless a role of that name exists.
    coroutine::Task<void> create_superuser_if_missing(Database& database, String8 role, String8 password);
}
