module;
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

module plexdb.support.openssl.tls;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;

namespace plexdb::support::tls {
    const bool AVAILABLE = true;

    constexpr U64 READ_BYTES = 16 * 1024; // the most a TLS record holds

    static SSL_CTX* native(const ServerContext& context) {
        return static_cast<SSL_CTX*>(context.handle);
    }

    static SSL* native(const Session& session) {
        return static_cast<SSL*>(session.handle);
    }

    // ========================================================================
    // context
    // ========================================================================
    ServerContext::ServerContext(void* in)
        : handle(in) {
    }

    ServerContext::~ServerContext() {
        SSL_CTX_free(native(*this));
    }

    ServerContext::ServerContext(ServerContext&& o) noexcept
        : handle(o.handle) {
        o.handle = nullptr;
    }

    ServerContext& ServerContext::operator=(ServerContext&& o) noexcept {
        swap(handle, o.handle);
        return *this;
    }

    static Unexpected<AutoString8> failure(String8 what) {
        char reason[256];
        ERR_error_string_n(ERR_get_error(), reason, sizeof(reason));
        ERR_clear_error();
        return Unexpected<AutoString8>{AutoString8(what) + ": " + static_cast<const char*>(reason)};
    }

    Expected<ServerContext, AutoString8> create_server_context(String8 certificate_path, String8 key_path) {
        ERR_clear_error();
        ServerContext context{SSL_CTX_new(TLS_server_method())};
        SSL_CTX*      ctx = native(context);
        if (ctx == nullptr || SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) != 1) {
            return failure("could not set up TLS");
        }
        SSL_CTX_set_options(ctx, SSL_OP_NO_RENEGOTIATION | SSL_OP_CIPHER_SERVER_PREFERENCE);
        if (SSL_CTX_use_certificate_chain_file(ctx, AutoString8(certificate_path).c_str) != 1) {
            return failure("could not load the TLS certificate");
        }
        // @note also checks that the key belongs to the certificate
        if (SSL_CTX_use_PrivateKey_file(ctx, AutoString8(key_path).c_str, SSL_FILETYPE_PEM) != 1) {
            return failure("could not load the TLS key");
        }
        return context;
    }

    // ========================================================================
    // session
    // ========================================================================
    Session::Session(const ServerContext& context)
        : handle(SSL_new(native(context))) {
        BIO* incoming = BIO_new(BIO_s_mem());
        BIO* outgoing = BIO_new(BIO_s_mem());
        assert_true_always(handle != nullptr && incoming != nullptr && outgoing != nullptr, "no memory for a TLS session");
        SSL_set_bio(native(*this), incoming, outgoing); // owns both
        SSL_set_accept_state(native(*this));
    }

    Session::~Session() {
        SSL_free(native(*this));
    }

    static void take_outgoing(SSL* ssl, DynamicArray<U8>& out) {
        BIO* outgoing = SSL_get_wbio(ssl);
        U64  pending  = BIO_ctrl_pending(outgoing);
        if (pending == 0) {
            return;
        }
        U64 start = out.length;
        resize(out, start + pending);
        size_t taken = 0;
        BIO_read_ex(outgoing, out.ptr + start, pending, &taken);
        assert_true(taken == pending, "a memory BIO holds what it says");
    }

    // @note also runs the handshake, which reading does until it is finished
    static Status decrypt(SSL* ssl, DynamicArray<U8>& plain) {
        while (true) {
            U64 start = plain.length;
            resize(plain, start + READ_BYTES);
            size_t    count = 0;
            const int read  = SSL_read_ex(ssl, plain.ptr + start, READ_BYTES, &count);
            resize(plain, start + count);
            if (read == 1) {
                continue;
            }
            switch (SSL_get_error(ssl, read)) {
                case SSL_ERROR_WANT_READ:
                    return Status::Open;
                case SSL_ERROR_ZERO_RETURN:
                    return Status::Closed;
                default:
                    return Status::Failed;
            }
        }
    }

    Status receive(Session& session, TArrayView<const U8> bytes, DynamicArray<U8>& plain, DynamicArray<U8>& reply) {
        SSL*   ssl     = native(session);
        size_t written = 0;
        // @note the error queue is per thread, and SSL_get_error reads it
        ERR_clear_error();
        if (BIO_write_ex(SSL_get_rbio(ssl), bytes.ptr, bytes.length, &written) != 1 || written != bytes.length) {
            return Status::Failed;
        }
        const Status status = decrypt(ssl, plain);
        ERR_clear_error();
        take_outgoing(ssl, reply); // an alert when it failed
        return status;
    }

    bool send(Session& session, TArrayView<const U8> plain, DynamicArray<U8>& out) {
        SSL* ssl = native(session);
        if (plain.length == 0) {
            return true;
        }
        ERR_clear_error();
        size_t     written = 0;
        const bool sent    = SSL_is_init_finished(ssl) && SSL_write_ex(ssl, plain.ptr, plain.length, &written) == 1;
        ERR_clear_error();
        take_outgoing(ssl, out);
        return sent && written == plain.length;
    }
}
