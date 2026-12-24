module plexdb.support.openssl.tls;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;

namespace plexdb::support::tls {
    const bool AVAILABLE = false;

    ServerContext::ServerContext(void*) {
    }
    ServerContext::~ServerContext() {
    }
    ServerContext::ServerContext(ServerContext&&) noexcept {
    }
    ServerContext& ServerContext::operator=(ServerContext&&) noexcept {
        return *this;
    }

    Expected<ServerContext, AutoString8> create_server_context(String8, String8) {
        return Unexpected<AutoString8>{AutoString8("this build has no TLS, configure it with PLEXDB_ENABLE_TLS")};
    }

    // @note there is no context to create a session from
    Session::Session(const ServerContext&) {
        assert_true_always(false, "this build has no TLS");
    }
    Session::~Session() {
    }

    Status receive(Session&, TArrayView<const U8>, DynamicArray<U8>&, DynamicArray<U8>&) {
        return Status::Failed;
    }

    bool send(Session&, TArrayView<const U8>, DynamicArray<U8>&) {
        return false;
    }
}
