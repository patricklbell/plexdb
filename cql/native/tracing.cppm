export module cql.native.tracing;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.engine;
import cql.language.statements;

using namespace plexdb;

export namespace cql::native {
    // the progress of a request, always logged and also kept as a session if the client asked for a
    // trace
    struct RequestTrace {
        S64                            started_us; // on the monotonic clock
        Optional<engine::TraceSession> session;
    };

    RequestTrace begin_trace(String8 request, bool keep_session);
    S64          elapsed_us(const RequestTrace& trace);
    void         trace_step(RequestTrace& trace, String8 activity);
    void         trace_query(RequestTrace& trace, String8 query, const Statement* parsed);
    void         trace_bound_values(RequestTrace& trace, const DynamicArray<Term>& values);
    // fixes the session's duration and makes it readable by clients
    void finish_trace(RequestTrace& trace, engine::RecentTraces& traces);
}
