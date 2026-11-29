module;
#include <coroutine>

export module cql.native.framing;

import plexdb.base;
import plexdb.os;
import plexdb.os.uring;
import plexdb.aio;
import plexdb.dynamic.containers;
import plexdb.btree;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;
import plexdb.coroutine;
import plexdb.tcp;
import plexdb.pager;

import cql.crc;
import cql.parsers;
import cql.column_types;
import cql.engine;
import cql.engine.types;
import cql.engine.column_value;
import cql.engine.statements;
import cql.engine.evaluator;
import cql.engine.io;
import cql.native.wire;
import cql.log;
import cql.lz4;

import xxhash;
export import cql.native.protocol;
export import cql.native.connection;
export import cql.native.decode;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;

export namespace cql::native {
    // ========================================================================
    // output
    // ========================================================================
    struct Frame {
        DynamicArray<U8> body;
        ConnectionState* conn;
        U8               op;
        S16              stream;
    };

    // reading envelopes: each returns false once the connection is closed or failed
    void                  consume_front(DynamicArray<U8>& buf, U64 n);
    coroutine::Task<bool> fill_to(ConnectionState& c, DynamicArray<U8>& buf, U64 n);
    // total size of the envelope whose header starts at `header`, or 0 if its length is invalid
    U64                   envelope_size(const U8* header);
    // appends one v5 outer frame's (decompressed) payload to `payload`
    coroutine::Task<bool> read_v5_frame(ConnectionState& c, DynamicArray<U8>& buf, DynamicArray<U8>& payload, bool& self_contained);

    // Appends whatever arrives next to buf; false once the connection is closed or failed.
    coroutine::Task<bool> try_append_tcp_read(const tcp::Request& req, DynamicArray<U8>& buf);

    coroutine::Task<> send_block(const tcp::Request& req, const U8* data, U64 len);
    // Sends one envelope on f.conn using its negotiated version and framing. Holds the
    // connection's write lock for the whole envelope so concurrent writers never interleave.
    coroutine::Task<> send_frame(Frame& f);
}
