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

    // Outcome of one wait on a connection, kept in the waiting coroutine's frame: the
    // coroutine runs after it is woken, by when the connection may be gone.
    struct IOResult {
        Error error = Error::None;
        U32   count = 0;
    };

    // @note reads and writes have independent waiters so one coroutine may write to a
    // connection while another is suspended reading from it.
    struct IOWaiter {
        coroutine::Waker waker;
        IOResult*        result = nullptr;
        // receives a copy of the bytes that arrived, for completions whose buffer is reused
        DynamicArray<U8>* out = nullptr;
    };

    struct Connection {
        os::Handle     client;
        coroutine::Job task;
        Request        req;
        // distinguishes this connection from a previous one that held the same (since reused)
        // handle and entry
        U32 generation = 0;
        // receives and sends fail from here on, so that the handler returns
        bool closing = false;
        // closed, and removed from its listener once every coroutine it woke has run
        bool closed = false;

        IOWaiter read_waiter;
        IOWaiter write_waiter;
    };

    // Hands a pending waiter its result and wakes it.
    void complete(IOWaiter& w, Error error, U32 count = 0, const U8* received = nullptr);

    // Whether the connection a coroutine started using at `generation` still sends and receives.
    bool still_open(const Connection& conn, U32 generation);

    // Waits until at least one byte arrives and appends what arrived to `out`.
    // @note holds no network buffer while waiting
    inline coroutine::Task<Error> receive(const Request& req, DynamicArray<U8>& out) {
        co_return co_await (*req.receive)(req.connection, &out);
    }
    // Sends all `byte_count` bytes. `data` must stay valid until this completes.
    inline coroutine::Task<Error> send(const Request& req, const U8* data, U64 byte_count) {
        co_return co_await (*req.send)(req.connection, data, byte_count);
    }

    // Serves one connection; the listener runs it as the connection's job and closes the
    // connection once it returns.
    // @precondition returns soon after a receive or send fails: nothing else ends it
    template<typename F>
    concept ConnectionHandler = requires(F f, Request connection) {
        { f(connection) } -> SameAs<coroutine::Task<>>;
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
