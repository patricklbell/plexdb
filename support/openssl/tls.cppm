export module plexdb.support.openssl.tls;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;

using namespace plexdb;

// Server-side TLS 1.2 and 1.3 between byte buffers: it does no I/O and never blocks
export namespace plexdb::support::tls {
    // false when built without PLEXDB_ENABLE_TLS, creating a context then fails
    extern const bool AVAILABLE;

    // a certificate and its private key, to be shared by sessions
    struct ServerContext {
        void* handle = nullptr;

        explicit ServerContext(void* in);
        ~ServerContext();
        ServerContext(ServerContext&& o) noexcept;
        ServerContext& operator=(ServerContext&& o) noexcept;
        ServerContext(const ServerContext&)            = delete;
        ServerContext& operator=(const ServerContext&) = delete;
    };

    // from PEM files, the certificate's with any intermediate certificates after it
    Expected<ServerContext, AutoString8> create_server_context(String8 certificate_path, String8 key_path);

    // one client's connection
    struct Session {
        void* handle = nullptr;

        explicit Session(const ServerContext& context);
        ~Session();
        Session(const Session&)            = delete;
        Session& operator=(const Session&) = delete;
    };

    enum class Status : U8 {
        Open,
        Closed, // by the client, in order
        Failed,
    };

    // Takes bytes from the client: appends what they decrypt to to `plain`, and what must be sent
    // in reply, such as the server's half of the handshake, to `reply`.
    Status receive(Session& session, TArrayView<const U8> bytes, DynamicArray<U8>& plain, DynamicArray<U8>& reply);

    // Appends the encryption of `plain` to `out`; false when the session is not open.
    bool send(Session& session, TArrayView<const U8> plain, DynamicArray<U8>& out);
}
