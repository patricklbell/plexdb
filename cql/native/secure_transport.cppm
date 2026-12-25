module;
#include <coroutine>

export module cql.native.secure_transport;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.support.openssl.tls;
import plexdb.tcp;

using namespace plexdb;

export namespace cql::native {
    // Encrypts a client's connection: `secured` is used like the connection's own tcp::Request.
    // @note non-movable: `secured` points at it. It must outlive whatever sends or receives, and
    // `closed` be set before the connection goes
    struct SecureTransport {
        tcp::Request          raw;
        support::tls::Session session;
        DynamicArray<U8>      unsent; // encrypted, in the order it must be sent
        coroutine::Mutex      sending;
        bool                  closed = false;
        tcp::ReceiveFunctor   receive;
        tcp::SendFunctor      send;
        tcp::Request          secured;

        SecureTransport(const tcp::Request& in, const support::tls::ServerContext& context);
        SecureTransport(const SecureTransport&)            = delete;
        SecureTransport& operator=(const SecureTransport&) = delete;
    };
}
