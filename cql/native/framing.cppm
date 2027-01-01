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
        // set on the response to a traced request: the envelope carries the tracing flag and the
        // body starts with this trace session id
        const column_types::UUID* tracing_id = nullptr;
        // warnings for the client, sent from v4 on: the envelope carries the warning flag and the
        // body starts with them, after the trace session id
        const DynamicArray<AutoString8>* warnings = nullptr;
    };

    // Bytes received but not yet consumed.
    struct ReceiveBuffer {
        DynamicArray<U8> bytes;
        U64              consumed = 0; // leading bytes of `bytes` no longer needed
    };
    // @note valid until the next fill_to or consume
    TArrayView<const U8> unread(const ReceiveBuffer& buf);
    void                 consume(ReceiveBuffer& buf, U64 n);
    // receives until `n` bytes are unread; false once the connection is closed or failed
    coroutine::Task<bool> fill_to(Connection& c, ReceiveBuffer& buf, U64 n);
    // total size of the envelope whose header starts at `header`, or 0 if its length is invalid
    U64 envelope_size(const U8* header);
    // appends one v5 outer frame's (decompressed) payload to `payload`; false as for fill_to
    coroutine::Task<bool> read_v5_frame(Connection& c, ReceiveBuffer& buf, DynamicArray<U8>& payload, bool& self_contained);

    // Appends whatever arrives next to buf; false once the connection is closed or failed.
    coroutine::Task<bool> try_append_tcp_read(const tcp::Request& req, DynamicArray<U8>& buf);

    // Queues one envelope on f.conn, in its negotiated version and framing, to be sent in the
    // background; waits only while too much is unsent. Dropped once the connection failed.
    coroutine::Task<> send_frame(Frame& f);
    // returns once everything queued is sent or the connection failed
    coroutine::Task<> finish_sending(Connection& c);
}
