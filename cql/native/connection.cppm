module;
#include <coroutine>

export module cql.native.connection;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.tcp;

import cql.native.request_slots;

using namespace plexdb;

export namespace cql::native {
    // The socket of one client and the wire format negotiated on it.
    struct Connection {
        const tcp::Request* req   = nullptr;
        RequestSlots*       slots = nullptr;

        U8   version      = 4;
        bool framed       = false; // v5 outer framing
        bool compressed   = false; // lz4
        bool write_failed = false; // later sends are dropped

        DynamicArray<U8>     unsent; // whole envelopes, in the order they go out
        coroutine::JobSet    sender; // at most one job, which sends until nothing is unsent
        coroutine::WaitQueue sent;
    };
}
