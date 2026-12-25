export module cql.engine.tracing;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.column_types;

using namespace plexdb;

export namespace cql::engine {
    // a step of a traced request, a row of system_traces.events
    struct TraceEvent {
        column_types::UUID id{}; // a timeuuid of when it happened
        AutoString8        activity;
        S32                elapsed_us = 0; // since the request began
    };

    // a request a client asked to trace, a row of system_traces.sessions
    struct TraceSession {
        column_types::UUID                           id{};
        AutoString8                                  request; // what ran, such as "Execute CQL3 query"
        S64                                          started_at_ms = 0;
        S32                                          duration_us   = 0;
        DynamicArray<Pair<AutoString8, AutoString8>> parameters;
        DynamicArray<TraceEvent>                     events;
    };

    // the last traced requests to finish, oldest first
    struct RecentTraces {
        DynamicDeque<TraceSession> sessions;
    };

    // drops the oldest session once there are too many
    void keep_trace(RecentTraces& traces, const TraceSession& session);
}
