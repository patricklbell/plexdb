module;
#include <coroutine>

export module cql.engine;

export import cql.engine.database;
export import cql.engine.result;
export import cql.engine.row_sink;

import cql.column_types;
import cql.language.statements;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;

using namespace plexdb;

export namespace cql::engine {
    struct RequestOptions {
        Optional<S64> timestamp_us;
    };

    // `keyspace` resolves unqualified names. USE returns the new keyspace in KeyspaceSet.
    coroutine::Task<ExecutionResult> execute(Database& database, const Statement& statement, String8 keyspace, RowSink sink, RequestOptions options = {});

    // A step of a traced request, as recorded in system_traces.events.
    struct TraceEvent {
        column_types::UUID id{}; // a timeuuid of when it happened
        AutoString8        activity;
        S32                elapsed_us = 0; // since the request began
    };

    // A request a client asked to trace, as recorded in system_traces.sessions.
    struct TraceSession {
        column_types::UUID                           id{};
        AutoString8                                  request; // what ran, such as "Execute CQL3 query"
        S64                                          started_at_ms = 0;
        S32                                          duration_us   = 0;
        DynamicArray<Pair<AutoString8, AutoString8>> parameters;
        DynamicArray<TraceEvent>                     events;
    };

    // A version-1 UUID of the current time, greater than every one this process made before.
    column_types::UUID new_timeuuid();

    // Writes the session and event rows of a finished trace in its own transaction.
    coroutine::Task<void> record_trace(Database& database, const TraceSession& trace);
}
