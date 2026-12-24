module;
#include <coroutine>

module cql.native.secure_transport;

namespace cql::native {
    namespace tls = support::tls;

    // sends everything encrypted before it was called
    static coroutine::Task<tcp::Error> send_unsent(SecureTransport& t) {
        co_await coroutine::lock(t.sending);
        coroutine::LockGuard guard{&t.sending};
        while (t.unsent.length > 0) {
            if (t.closed) {
                co_return tcp::Error::ConnectionClosed;
            }
            const DynamicArray<U8> bytes = move(t.unsent);
            t.unsent                     = {};
            if (tcp::Error error = co_await tcp::send(t.raw, bytes.ptr, bytes.length); error != tcp::Error::None) {
                t.closed = true;
                co_return error;
            }
        }
        co_return tcp::Error::None;
    }

    // returns once it appended something to `plain`
    static coroutine::Task<tcp::Error> receive_plain(SecureTransport& t, DynamicArray<U8>& plain) {
        const U64 start = plain.length;
        while (plain.length == start) {
            DynamicArray<U8> bytes;
            if (tcp::Error error = co_await tcp::receive(t.raw, bytes); error != tcp::Error::None) {
                co_return error;
            }
            const U64         unsent = t.unsent.length;
            const tls::Status status = tls::receive(t.session, {bytes.ptr, bytes.length}, plain, t.unsent);
            if (t.unsent.length > unsent) {
                if (tcp::Error error = co_await send_unsent(t); error != tcp::Error::None) {
                    co_return error;
                }
            }
            if (status != tls::Status::Open && plain.length == start) {
                co_return status == tls::Status::Closed ? tcp::Error::ConnectionClosed : tcp::Error::Other;
            }
        }
        co_return tcp::Error::None;
    }

    static coroutine::Task<tcp::Error> send_plain(SecureTransport& t, TArrayView<const U8> plain) {
        if (!tls::send(t.session, plain, t.unsent)) {
            co_return tcp::Error::Other;
        }
        co_return co_await send_unsent(t);
    }

    SecureTransport::SecureTransport(const tcp::Request& in, const tls::ServerContext& context)
        : raw(in)
        , session(context)
        , receive([this](tcp::Connection*, DynamicArray<U8>* out) { return receive_plain(*this, *out); })
        , send([this](tcp::Connection*, const U8* data, U64 byte_count) { return send_plain(*this, {data, byte_count}); })
        , secured{.connection = in.connection, .receive = &receive, .send = &send} {
    }
}
