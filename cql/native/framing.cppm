module;
#include <coroutine>

export module cql.native.framing;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.coroutine;
import plexdb.tcp;

import cql.column_types;
import cql.native.connection;

using namespace plexdb;
using namespace cql;

export namespace cql::native {
    // ========================================================================
    // output
    // ========================================================================
    struct Frame {
        DynamicArray<U8> body;
        Connection*      conn;
        U8               op;
        S16              stream;
        // Set on the response to a traced request: the envelope carries the tracing flag and the
        // body starts with this trace session id.
        const column_types::UUID* tracing_id = nullptr;
        // Warnings for the client, sent from v4 on: the envelope carries the warning flag and the
        // body starts with them, after the trace session id.
        const DynamicArray<AutoString8>* warnings = nullptr;
    };

    // reading envelopes: each returns false once the connection is closed or failed
    void                  consume_front(DynamicArray<U8>& buf, U64 n);
    coroutine::Task<bool> fill_to(Connection& c, DynamicArray<U8>& buf, U64 n);
    // total size of the envelope whose header starts at `header`, or 0 if its length is invalid
    U64 envelope_size(const U8* header);
    // appends one v5 outer frame's (decompressed) payload to `payload`
    coroutine::Task<bool> read_v5_frame(Connection& c, DynamicArray<U8>& buf, DynamicArray<U8>& payload, bool& self_contained);

    // Appends whatever arrives next to buf; false once the connection is closed or failed.
    coroutine::Task<bool> try_append_tcp_read(const tcp::Request& req, DynamicArray<U8>& buf);

    // Sends one envelope on f.conn using its negotiated version and framing. Holds the
    // connection's write lock for the whole envelope so concurrent writers never interleave.
    coroutine::Task<> send_frame(Frame& f);
}
