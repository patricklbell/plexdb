module;
#include <plexdb/macros/macros.h>
#include <coroutine>

export module plexdb.tcp.types;

import plexdb.os;
import plexdb.base;
import plexdb.arena;
import plexdb.coroutine;

using namespace plexdb;

export namespace plexdb::tcp {
    constexpr int MAX_CONCURRENT_CONNECTIONS = 1000;
    struct Connection;

    // ========================================================================
    // request handling
    // ========================================================================
    enum class Error {
        None = 0,
        ConnectionClosed,
        Other,
    };

    using ReceiveFunctor = AutoFunctor<coroutine::Task<Error>(Connection*, DynamicArray<U8>*)>;
    using SendFunctor    = AutoFunctor<coroutine::Task<Error>(Connection*, const U8*, U64)>;

    struct Request {
        Connection*     connection;
        ReceiveFunctor* receive;
        SendFunctor*    send;
    };

    // @note reads and writes have independent waiters so one coroutine may write to a
    // connection while another is suspended reading from it.
    struct IOWaiter {
        U32                     count = 0;
        Error                   error = Error::None;
        std::coroutine_handle<> handle{};
        // received bytes, only valid inside the resumed coroutine's await_resume
        const U8* received = nullptr;
    };

    struct Connection {
        os::Handle                                               client;
        Optional<coroutine::Task<void, coroutine::Start::Eager>> task;
        Request                                                  req;
        // distinguishes completions for this connection from a previous one
        // that held the same (since reused) handle
        U32 generation;

        IOWaiter read_waiter;
        IOWaiter write_waiter;
    };

    // Resumes and clears a pending waiter with the given result.
    inline void resume_waiter(IOWaiter& w, Error error, U32 count = 0, const U8* received = nullptr) {
        if (!w.handle) {
            return;
        }
        w.error                   = error;
        w.count                   = count;
        w.received                = received;
        std::coroutine_handle<> h = w.handle;
        w.handle                  = std::coroutine_handle<>{};
        h.resume();
    }

    // Waits until at least one byte arrives and appends what arrived to `out`.
    // @note holds no network buffer while waiting
    inline coroutine::Task<Error> receive(const Request& req, DynamicArray<U8>& out) {
        co_return co_await (*req.receive)(req.connection, &out);
    }
    // Sends all `byte_count` bytes. `data` must stay valid until this completes.
    inline coroutine::Task<Error> send(const Request& req, const U8* data, U64 byte_count) {
        co_return co_await (*req.send)(req.connection, data, byte_count);
    }

    template<typename F>
    concept ConnectionHandler = requires(F f, Request connection) {
        { f(connection) } -> SameAs<coroutine::Task<void, coroutine::Start::Eager>>;
    };

    // ========================================================================
    // stats
    // ========================================================================
    struct Stats {
        U64 dropped_connections = 0;
        U64 total_connections   = 0;
        U64 active_connections  = 0;
        U64 total_bytes_read    = 0;
        U64 total_bytes_written = 0;
    };
}
