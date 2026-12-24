#include <catch2/catch_test_macros.hpp>
#include <coroutine>
#include <cql/test_macros/test_macros.h>
#if PLEXDB_ENABLE_TLS
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#endif

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.expected;
import plexdb.aio;
import plexdb.os;
import plexdb.pager;
import plexdb.support.openssl.tls;
import plexdb.test.pager_helpers;
import plexdb.test.server_helpers;

import cql.native;
import cql.test_helpers;

using namespace plexdb;
using namespace cql;
using namespace cql::test;

#if !PLEXDB_ENABLE_TLS

TEST_CASE("a build without TLS refuses to serve with a certificate", "[cql.native][tls]") {
    CHECK_FALSE(support::tls::AVAILABLE);
    CHECK_FALSE(support::tls::create_server_context("cert.pem", "key.pem"));
}

#else

namespace {
    // a self-signed certificate and its key, in files that last as long as this
    struct TestCertificate {
        AutoString8 certificate_path;
        AutoString8 key_path;

        explicit TestCertificate(String8 name)
            : certificate_path(AutoString8(name) + ".cert.pem")
            , key_path(AutoString8(name) + ".key.pem") {
            EVP_PKEY* key         = EVP_EC_gen("P-256");
            X509*     certificate = X509_new();
            X509_gmtime_adj(X509_getm_notBefore(certificate), -60);
            X509_gmtime_adj(X509_getm_notAfter(certificate), 3600);
            X509_set_pubkey(certificate, key);
            X509_NAME_add_entry_by_txt(X509_get_subject_name(certificate), "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("test"), -1, -1, 0);
            X509_set_issuer_name(certificate, X509_get_subject_name(certificate));
            REQUIRE(X509_sign(certificate, key, EVP_sha256()) > 0);

            BIO* certificate_file = BIO_new_file(certificate_path.c_str, "w");
            BIO* key_file         = BIO_new_file(key_path.c_str, "w");
            REQUIRE(PEM_write_bio_X509(certificate_file, certificate) == 1);
            REQUIRE(PEM_write_bio_PrivateKey(key_file, key, nullptr, nullptr, 0, nullptr, nullptr) == 1);
            BIO_free(certificate_file);
            BIO_free(key_file);
            X509_free(certificate);
            EVP_PKEY_free(key);
        }
        ~TestCertificate() {
            os::file_delete(certificate_path);
            os::file_delete(key_path);
        }
        TestCertificate(const TestCertificate&)            = delete;
        TestCertificate& operator=(const TestCertificate&) = delete;
    };

    struct TlsClient {
        os::Socket socket;
        SSL_CTX*   context;
        SSL*       ssl;

        TlsClient(U16 port, int version)
            : socket(client_connect(port))
            , context(SSL_CTX_new(TLS_client_method()))
            , ssl(SSL_new(context)) {
            SSL_set_min_proto_version(ssl, version);
            SSL_set_max_proto_version(ssl, version);
            SSL_set_bio(ssl, BIO_new(BIO_s_mem()), BIO_new(BIO_s_mem()));
            SSL_set_connect_state(ssl);
        }
        ~TlsClient() {
            SSL_free(ssl);
            SSL_CTX_free(context);
        }
        TlsClient(const TlsClient&)            = delete;
        TlsClient& operator=(const TlsClient&) = delete;
    };

    void flush(TlsClient& c) {
        U8  bytes[4096];
        int count = 0;
        while ((count = BIO_read(SSL_get_wbio(c.ssl), bytes, sizeof(bytes))) > 0) {
            os::socket_send_all(c.socket, bytes, U32(count));
        }
    }

    // false once the server closed the connection
    bool fill(TlsClient& c) {
        U8   bytes[4096];
        auto received = os::socket_receive(c.socket, bytes, sizeof(bytes));
        if (received.byte_count == 0) {
            return false;
        }
        return BIO_write(SSL_get_rbio(c.ssl), bytes, int(received.byte_count)) == int(received.byte_count);
    }

    bool send_all(TlsClient& c, const DynamicArray<U8>& bytes) {
        while (!SSL_is_init_finished(c.ssl)) {
            int result = SSL_do_handshake(c.ssl);
            flush(c);
            if (result != 1 && (SSL_get_error(c.ssl, result) != SSL_ERROR_WANT_READ || !fill(c))) {
                return false;
            }
        }
        bool sent = SSL_write(c.ssl, bytes.ptr, int(bytes.length)) == int(bytes.length);
        flush(c);
        return sent;
    }

    bool receive_all(TlsClient& c, U8* out, U64 byte_count) {
        for (U64 got = 0; got < byte_count;) {
            int read = SSL_read(c.ssl, out + got, int(byte_count - got));
            if (read > 0) {
                got += U64(read);
            } else if (SSL_get_error(c.ssl, read) != SSL_ERROR_WANT_READ || !fill(c)) {
                return false;
            }
        }
        return true;
    }

    struct Response {
        U8               opcode = 0xFF;
        DynamicArray<U8> body;
    };

    Response request(TlsClient& c, const DynamicArray<U8>& frame) {
        Response response;
        U8       header[9];
        if (!send_all(c, frame) || !receive_all(c, header, sizeof(header))) {
            return response;
        }
        response.opcode = header[4];
        resize(response.body, U64(header[5]) << 24 | U64(header[6]) << 16 | U64(header[7]) << 8 | U64(header[8]));
        CHECK(receive_all(c, response.body.ptr, response.body.length));
        return response;
    }

    bool contains_text(const DynamicArray<U8>& body, String8 text) {
        return find(String8(reinterpret_cast<const char*>(body.ptr), body.length), text).has_value();
    }
}

CQL_NATIVE_TEST_CASE("clients are served over TLS 1.2 and 1.3", "[cql.native][tls]") {
    TestCertificate certificate{"tls_serve"};
    auto            context = support::tls::create_server_context(certificate.certificate_path, certificate.key_path);
    REQUIRE(context);
    native::ServerConfig config{};
    config.tls = &*context;
    run_native_server_with_config(fixture, config, [](U16 port, os::Notifier& interrupt) {
        // several TLS records long
        AutoString8 large;
        for (U64 i = 0; i < 6000; i++) {
            large += "0123456789";
        }
        for (int version : {TLS1_2_VERSION, TLS1_3_VERSION}) {
            TlsClient c{port, version};
            CHECK(request(c, build_startup()).opcode == op::READY);
            AutoString8 ks = version == TLS1_2_VERSION ? "a"_as : "b"_as;
            CHECK(request(c, build_query(String8("CREATE KEYSPACE "_as + ks + ";"))).opcode == op::RESULT);
            CHECK(request(c, build_query(String8("CREATE TABLE "_as + ks + ".t (k int PRIMARY KEY, v text);"))).opcode == op::RESULT);
            CHECK(request(c, build_query(String8("INSERT INTO "_as + ks + ".t (k, v) VALUES (1, '" + large + "');"))).opcode == op::RESULT);
            Response rows = request(c, build_query(String8("SELECT v FROM "_as + ks + ".t;")));
            CHECK(rows.opcode == op::RESULT);
            CHECK(contains_text(rows.body, large));
        }
        os::signal_notify_safe(interrupt);
    });
}

CQL_NATIVE_TEST_CASE("a connection that does not speak TLS is closed, and others go on", "[cql.native][tls]") {
    TestCertificate certificate{"tls_refuse"};
    auto            context = support::tls::create_server_context(certificate.certificate_path, certificate.key_path);
    REQUIRE(context);
    native::ServerConfig config{};
    config.tls = &*context;
    run_native_server_with_config(fixture, config, [](U16 port, os::Notifier& interrupt) {
        TlsClient        good{port, TLS1_3_VERSION};
        os::Socket       plain   = client_connect(port);
        DynamicArray<U8> message = build_startup();
        os::socket_send_all(plain, message.ptr, U32(message.length));
        U8  reply[256];
        U64 received = 0;
        while (U64 count = os::socket_receive(plain, reply, sizeof(reply)).byte_count) {
            received += count;
        }
        CHECK(received < 16); // an alert at most
        CHECK(request(good, build_startup()).opcode == op::READY);

        // a client that goes away in the middle of its handshake
        {
            TlsClient gone{port, TLS1_3_VERSION};
            SSL_do_handshake(gone.ssl);
            flush(gone);
        }
        CHECK(request(good, build_query("SELECT * FROM system.local;")).opcode == op::RESULT);
        os::signal_notify_safe(interrupt);
    });
}

TEST_CASE("a certificate and key that do not belong together are refused", "[cql.native][tls]") {
    TestCertificate a{"tls_a"};
    TestCertificate b{"tls_b"};
    CHECK_FALSE(support::tls::create_server_context(a.certificate_path, b.key_path));
    CHECK_FALSE(support::tls::create_server_context("missing.pem", a.key_path));
}

#endif
