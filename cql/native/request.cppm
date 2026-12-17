module;
#include <coroutine>

export module cql.native.request;

import plexdb.base;
import plexdb.coroutine;

import cql.engine;
import cql.prepared;
import cql.native.connection;
import cql.native.decode;

using namespace plexdb;

export namespace cql::native {
    // What a statement request changes beyond its own response.
    struct RequestOutcome {
        Optional<AutoString8>           keyspace;      // a USE succeeded
        Optional<engine::SchemaChanged> schema_change; // to send to subscribed connections
    };

    // QUERY, PREPARE, EXECUTE or BATCH, or an unknown opcode: decodes the request, runs it and
    // sends its response. `keyspace` resolves unqualified names unless the request names one. A
    // `traced` statement is recorded in system_traces and its response carries the session id.
    coroutine::Task<RequestOutcome> handle_request(Connection& c, engine::Database& database, prepared::PreparedCache& cache, String8 keyspace, S16 stream, U8 op, Reader& r, bool traced);
}
