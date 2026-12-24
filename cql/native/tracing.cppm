export module cql.native.tracing;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.engine;
import cql.language.statements;

using namespace plexdb;

export namespace cql::native {
    // A request the client asked to trace.
    struct Tracing {
        engine::TraceSession session;
        S64                  started_us; // on the monotonic clock
    };

    Tracing begin_tracing(String8 request);
    void    trace_event(Tracing& trace, String8 activity);
    void    trace_query(Tracing& trace, String8 query);
    void    trace_bound_values(Tracing& trace, const DynamicArray<Term>& values);
    // Fixes the session's duration.
    void end_tracing(Tracing& trace);
}
