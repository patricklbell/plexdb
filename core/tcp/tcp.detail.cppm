module;
#include <plexdb/macros/macros.h>
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

export module plexdb.tcp.detail;

import plexdb.os;
import plexdb.os.uring;
import plexdb.aio;
import plexdb.base;
import plexdb.arena;
import plexdb.coroutine;
import plexdb.tcp.types;

using namespace plexdb;

namespace plexdb::tcp {
    // bytes requested per socket receive
    constexpr U32 IO_CHUNK_BYTE_COUNT = 64_kb;

    // @note the generation is truncated to fit uring's 60 bit user data; it
    // only needs to tell apart connections that reused the same handle
    inline U64 encode_token(const Connection& conn) {
        return (U64(conn.generation & 0x0FFF'FFFFu) << 32) | U64(conn.client.u32[0]);
    }

    inline Connection* find_by_token(MapFixedChained<os::Handle, Connection, 2_u64 * MAX_CONCURRENT_CONNECTIONS>& map, U64 token) {
        os::Handle  client = os::Handle{.u32 = {U32(token & 0xFFFF'FFFFu)}};
        Connection* conn   = find(map, client);
        return conn != nullptr && !conn->closed && (conn->generation & 0x0FFF'FFFFu) == U32(token >> 32) ? conn : nullptr;
    }

    // Spare capacity at the end of `out` for at least `byte_count` bytes, growing geometrically.
    inline U8* reserve_tail(DynamicArray<U8>& out, U64 byte_count) {
        if (out.capacity < out.length + byte_count) {
            reserve(out, max(out.length + byte_count, out.capacity * 2));
        }
        return out.ptr + out.length;
    }
}

export namespace plexdb::tcp {
    using ConnectionMap = MapFixedChained<os::Handle, Connection, 2_u64 * MAX_CONCURRENT_CONNECTIONS>;

    // ========================================================================
    // connection lifetime
    //   A connection's handler runs as the connection's job. When it returns, its handle is
    //   recorded in `finished` and the listener closes the connection in on_block, outside
    //   any coroutine. Closing hands ConnectionClosed to whatever still waits on the connection,
    //   such as another coroutine's send; the entry is kept in `closed` until the next on_block, so the
    //   coroutines that wake run while it is still valid.
    //   A connection that ends before its handler does is hung up: it keeps its handle, and its
    //   receives and sends fail until the handler returns.
    // ========================================================================
    template<typename H>
    coroutine::Task<> serve_connection(const H* handler, Connection* conn, DynamicArray<os::Handle>* finished) {
        co_await (*handler)(conn->req);
        push_back(*finished, conn->client);
    }

    // removes the entries closed before the last run of ready coroutines
    void retire_closed(ConnectionMap& map, DynamicArray<os::Handle>& closed);

    // @note holds no per-connection network buffer: receives draw from the
    // ring's provided buffers only once data has arrived, and sends go out
    // from the caller's memory
    struct UringListenerState {
        uring::Ring              ring;
        Stats                    stats;
        ConnectionMap            client_to_connection;
        U32                      next_generation = 0;
        ReceiveFunctor           receive_fn;
        SendFunctor              send_fn;
        DynamicArray<os::Handle> finished;
        DynamicArray<os::Handle> closed;
        bool                     stopping = false; // refuses new clients
        coroutine::WaitQueue     connection_closed;

        UringListenerState(uring::Ring r)
            : ring(move(r)) {
        }

        UringListenerState(UringListenerState&&) = default;

        ~UringListenerState();
    };

    struct SocketListenerState {
        // @note the accept loop drains the backlog on every wake, so level triggering can't spin
        static constexpr os::PollEventMask LISTEN_EVENTS =
            os::PollEventMask::Read | os::PollEventMask::Error | os::PollEventMask::HangUp;
        // Edge triggered: a client socket with unread pipelined requests (or free send
        // space) while its coroutine is busy elsewhere would otherwise wake the loop on
        // every iteration. receive/send only wait after an operation would block, and the
        // next readiness change after that is always reported, so no wake-up is lost.
        static constexpr os::PollEventMask CLIENT_EVENTS =
            os::PollEventMask::Read | os::PollEventMask::Write | os::PollEventMask::Error | os::PollEventMask::HangUp | os::PollEventMask::EdgeTriggered;

        os::Handle               socket;
        Stats                    stats;
        os::Poll*                poll;
        ConnectionMap            client_to_connection;
        U32                      next_generation = 0;
        ReceiveFunctor           receive_fn;
        SendFunctor              send_fn;
        DynamicArray<os::Handle> finished;
        DynamicArray<os::Handle> closed;
        bool                     stopping = false; // refuses new clients
        coroutine::WaitQueue     connection_closed;

        SocketListenerState(os::Handle s, os::Poll* p)
            : socket(s)
            , poll(p) {
        }

        SocketListenerState(SocketListenerState&& o) noexcept
            : socket(o.socket)
            , stats(move(o.stats))
            , poll(o.poll)
            , client_to_connection(move(o.client_to_connection))
            , next_generation(o.next_generation)
            , receive_fn(move(o.receive_fn))
            , send_fn(move(o.send_fn))
            , finished(move(o.finished))
            , closed(move(o.closed)) {
        }

        ~SocketListenerState();
    };

    void hang_up(UringListenerState& s, Connection& conn);
    void hang_up(SocketListenerState& s, Connection& conn);

    // refuses new clients, hangs up every connection and returns once their handlers have
    coroutine::Task<> close_listener(UringListenerState& s);
    coroutine::Task<> close_listener(SocketListenerState& s);

    // @precondition the connection's handler has returned
    void close_connection(UringListenerState& s, Connection& conn);
    void close_connection(SocketListenerState& s, Connection& conn);

    template<typename S>
    void close_finished(S& s) {
        for (os::Handle client : s.finished) {
            if (Connection* conn = find(s.client_to_connection, client); conn && !conn->closed) {
                close_connection(s, *conn);
            }
        }
        clear(s.finished);
    }

    template<typename S, typename H>
    void open_connection(S& s, const H* handler, os::Handle client) {
        // @note a handle closed earlier in this loop step may already be reused; its entry is
        // closed and its job finished
        Connection& conn  = *find_or_insert(s.client_to_connection, client);
        conn.client       = client;
        conn.generation   = s.next_generation++;
        conn.closing      = false;
        conn.closed       = false;
        conn.read_waiter  = {};
        conn.write_waiter = {};
        s.stats.total_connections++;
        s.stats.active_connections++;
        conn.req = Request{
            .connection = &conn,
            .receive    = &s.receive_fn,
            .send       = &s.send_fn,
        };
        coroutine::start(conn.task, serve_connection(handler, &conn, &s.finished));
    }

    aio::EventConsumer listen_uring_start(
        UringListenerState*           in_s,
        const ConnectionHandler auto* in_handler,
        os::Poll&                     poll
    ) {
        assert_true(static_cast<bool>(in_s->ring), "cannot listen to invalid uring");
        assert_true(!os::is_zero_handle(in_s->ring.event_fd), "uring ring missing event_fd");
        assert_true(in_s->ring.buffer_kind == uring::RingBuffers::Provided, "network ring needs provided buffers");

        in_s->receive_fn = ReceiveFunctor{[in_s](Connection* conn, DynamicArray<U8>* out) -> coroutine::Task<Error> {
            assert_true(!conn->closed, "receive on closed connection");
            assert_true(!conn->read_waiter.waker, "connection already has a receive pending");
            if (conn->closing) {
                co_return Error::ConnectionClosed;
            }

            // @note the completion copies what arrived into `out` before recycling its buffer
            IOResult result;
            co_await coroutine::Awaitable{
                [in_s, conn, out, r = &result](coroutine::Waker w) {
                    conn->read_waiter = IOWaiter{.waker = w, .result = r, .out = out};
                    assert_true_always(uring::sqe_push_recv(in_s->ring, conn->client, encode_token(*conn)), "failed to submit io_uring recv SQE");
                },
                []() {},
                [conn]() {
                    conn->read_waiter = {};
                }
            };
            co_return result.error;
        }};

        in_s->send_fn = SendFunctor{[in_s](Connection* conn, const U8* data, U64 byte_count) -> coroutine::Task<Error> {
            assert_true(!conn->closed, "send on closed connection");
            assert_true(!conn->write_waiter.waker, "connection already has a send pending");
            if (conn->closing) {
                co_return Error::ConnectionClosed;
            }

            // @note the sender may be another connection's coroutine
            U32 generation = conn->generation;
            while (byte_count > 0) {
                U32      chunk = U32(min(byte_count, U64(MAX_U32)));
                IOResult result;
                co_await coroutine::Awaitable{
                    [in_s, conn, data, chunk, r = &result](coroutine::Waker w) {
                        conn->write_waiter = IOWaiter{.waker = w, .result = r};
                        assert_true_always(uring::sqe_push_send(in_s->ring, conn->client, data, chunk, encode_token(*conn)), "failed to submit io_uring send SQE");
                    },
                    []() {},
                    [conn]() {
                        conn->write_waiter = {};
                    }
                };
                if (result.error != Error::None) {
                    co_return result.error;
                }
                if (!still_open(*conn, generation)) {
                    co_return Error::ConnectionClosed;
                }
                assert_true(result.count <= chunk, "sent more bytes than submitted");
                data += result.count;
                byte_count -= result.count;
            }
            co_return Error::None;
        }};

        assert_true_always(uring::sqe_push_multishot_accept(in_s->ring), "failed to submit io_uring multishot accept SQE");
        uring::sqe_submit_non_blocking(in_s->ring);
        os::poll_unblock_on(poll, in_s->ring.event_fd);

        return aio::EventConsumer{
            .max_events = 2,
            .on_unblock = aio::OnUnblockFunctor{
                [in_s, in_handler](const TArrayView<os::PollEvent>& events) mutable {
                    if (!aio::has_event_for(events, in_s->ring.event_fd)) {
                        return;
                    }
                    ZoneScopedN("loop::net_cqes");

                    bool has_new_events = uring::ring_drain_event_fd(in_s->ring);
                    if (!has_new_events) {
                        return;
                    }

                    while (uring::cqe_get_size(in_s->ring) > 0) {
                        auto cqe = uring::cqe_top(in_s->ring);
                        uring::cqe_pop(in_s->ring, 1);

                        visit(cqe, [&](const auto& ev) {
                            using T = RemoveCVRef<decltype(ev)>;
                            if constexpr (SameAs<T, uring::RecvEvent>) {
                                Connection* conn = find_by_token(in_s->client_to_connection, ev.token);
                                if (conn == nullptr || !conn->read_waiter.waker) {
                                    if (ev.has_buffer) {
                                        uring::recv_buffer_recycle(in_s->ring, ev.buffer_id);
                                    }
                                    return;
                                }

                                // @note every provided buffer belongs to a completion still queued in this
                                // batch, and each is recycled before the retry is submitted in on_block
                                if (ev.error == uring::Error::NoBuffers) {
                                    assert_true_always(uring::sqe_push_recv(in_s->ring, conn->client, ev.token), "failed to resubmit io_uring recv SQE");
                                    return;
                                }

                                in_s->stats.total_bytes_read += ev.byte_count;
                                Error error = ev.error != uring::Error::None ? Error::Other
                                            : ev.byte_count == 0             ? Error::ConnectionClosed
                                                                             : Error::None;
                                complete(conn->read_waiter, error, ev.byte_count, ev.data);
                                if (ev.has_buffer) {
                                    uring::recv_buffer_recycle(in_s->ring, ev.buffer_id);
                                }
                            } else if constexpr (SameAs<T, uring::SendEvent>) {
                                Connection* conn = find_by_token(in_s->client_to_connection, ev.token);
                                if (conn == nullptr || !conn->write_waiter.waker) {
                                    return;
                                }

                                in_s->stats.total_bytes_written += ev.byte_count;
                                Error error = ev.error != uring::Error::None ? Error::Other
                                            : ev.byte_count == 0             ? Error::ConnectionClosed
                                                                             : Error::None;
                                complete(conn->write_waiter, error, ev.byte_count);
                            } else if constexpr (Either<T, uring::AcceptEvent, uring::MultishotAcceptEvent>) {
                                if constexpr (SameAs<T, uring::MultishotAcceptEvent>) {
                                    if (!ev.more) {
                                        // @note an error that terminated the accept (e.g. out of fds) would
                                        // recur immediately, so back off before re-arming
                                        bool rearmed = ev.error == uring::Error::None
                                                         ? uring::sqe_push_multishot_accept(in_s->ring)
                                                         : uring::sqe_push_accept_retry(in_s->ring);
                                        assert_true_always(rearmed, "failed to re-arm io_uring accept");
                                    }
                                } else {
                                    assert_true_always(uring::sqe_push_accept(in_s->ring), "failed to submit io_uring accept SQE");
                                }
                                // @note a failed accept only drops this one connection attempt;
                                // the listener keeps accepting others.
                                if (ev.error != uring::Error::None) {
                                    return;
                                }

                                if (in_s->stopping || in_s->stats.active_connections >= MAX_CONCURRENT_CONNECTIONS) {
                                    in_s->stats.dropped_connections++;
                                    assert_true_always(uring::sqe_push_close(in_s->ring, ev.client), "failed to submit io_uring close SQE");
                                    return;
                                }

                                os::socket_set_option(ev.client, os::SocketOption::NoDelay, true);
                                open_connection(*in_s, in_handler, ev.client);
                            } else if constexpr (SameAs<T, uring::AcceptRetryEvent>) {
                                assert_true_always(uring::sqe_push_multishot_accept(in_s->ring), "failed to re-arm io_uring multishot accept SQE");
                            }
                            // @note CloseEvent/CancelEvent need nothing: only connections that were
                            // already closed are ever closed again
                        });
                    }
                }
            },
            .on_block = aio::OnBlockFunctor{[in_s]() {
                retire_closed(in_s->client_to_connection, in_s->closed);
                close_finished(*in_s);
                ZoneScopedN("loop::net_submit");
                uring::sqe_submit_non_blocking(in_s->ring);
            }}
        };
    }

    aio::EventConsumer listen_socket_start(
        SocketListenerState*          in_s,
        const ConnectionHandler auto* in_handler,
        os::Poll&                     poll
    ) {
        os::socket_set_option(in_s->socket, os::SocketOption::NonBlocking, true);

        in_s->receive_fn = ReceiveFunctor{[in_s](Connection* conn, DynamicArray<U8>* out) -> coroutine::Task<Error> {
            assert_true(!conn->closed, "receive on closed connection");
            assert_true(!conn->read_waiter.waker, "connection already has a receive pending");
            if (conn->closing) {
                co_return Error::ConnectionClosed;
            }

            while (true) {
                auto result = os::socket_receive(conn->client, reserve_tail(*out, IO_CHUNK_BYTE_COUNT), IO_CHUNK_BYTE_COUNT);
                if (result.byte_count > 0 && result.error == os::SocketError::None) {
                    out->length += result.byte_count;
                    in_s->stats.total_bytes_read += result.byte_count;
                    co_return Error::None;
                }

                switch (result.error) {
                    case os::SocketError::None:
                        co_return Error::ConnectionClosed;
                    case os::SocketError::WouldBlock: {
                        IOResult ready;
                        co_await coroutine::Awaitable{
                            [conn, r = &ready](coroutine::Waker w) {
                                conn->read_waiter = IOWaiter{.waker = w, .result = r};
                            },
                            []() {},
                            [conn]() {
                                conn->read_waiter = {};
                            }
                        };
                        if (ready.error != Error::None) {
                            co_return Error::ConnectionClosed;
                        }
                        continue;
                    }
                    case os::SocketError::Timeout:
                    case os::SocketError::ConnectionClosed:
                    case os::SocketError::ConnectionRefused:
                    case os::SocketError::ConnectionReset:
                        co_return Error::ConnectionClosed;
                    case os::SocketError::Other:
                        co_return Error::Other;
                }
                assert_true(false, "unhandled socket error");
                co_return Error::Other;
            }
        }};

        in_s->send_fn = SendFunctor{[in_s](Connection* conn, const U8* data, U64 byte_count) -> coroutine::Task<Error> {
            assert_true(!conn->closed, "send on closed connection");
            assert_true(!conn->write_waiter.waker, "connection already has a send pending");
            if (conn->closing) {
                co_return Error::ConnectionClosed;
            }

            // @note the sender may be another connection's coroutine
            U32 generation = conn->generation;
            while (byte_count > 0) {
                auto result = os::socket_send(conn->client, data, U32(min(byte_count, U64(MAX_U32))));
                if (result.byte_count > 0 && result.error == os::SocketError::None) {
                    data += result.byte_count;
                    byte_count -= result.byte_count;
                    in_s->stats.total_bytes_written += result.byte_count;
                    continue;
                }

                switch (result.error) {
                    case os::SocketError::None:
                        assert_true(false, "zero-length send with no error");
                        co_return Error::Other;
                    case os::SocketError::WouldBlock: {
                        IOResult ready;
                        co_await coroutine::Awaitable{
                            [conn, r = &ready](coroutine::Waker w) {
                                conn->write_waiter = IOWaiter{.waker = w, .result = r};
                            },
                            []() {},
                            [conn]() {
                                conn->write_waiter = {};
                            }
                        };
                        if (ready.error != Error::None || !still_open(*conn, generation)) {
                            co_return Error::ConnectionClosed;
                        }
                        continue;
                    }
                    case os::SocketError::Timeout:
                    case os::SocketError::ConnectionClosed:
                    case os::SocketError::ConnectionRefused:
                    case os::SocketError::ConnectionReset:
                        co_return Error::ConnectionClosed;
                    case os::SocketError::Other:
                        co_return Error::Other;
                }
                assert_true(false, "unhandled socket error");
                co_return Error::Other;
            }
            co_return Error::None;
        }};

        os::poll_unblock_on(poll, in_s->socket, SocketListenerState::LISTEN_EVENTS);

        return aio::EventConsumer{
            .max_events = U64(MAX_CONCURRENT_CONNECTIONS) + 2,
            .on_unblock = aio::OnUnblockFunctor{
                [in_s, in_handler](const TArrayView<os::PollEvent>& events) mutable {
                    for (const auto& event : events) {
                        bool has_read  = ((event.events) & os::PollEventMask::Read) != os::PollEventMask::None;
                        bool has_write = ((event.events) & os::PollEventMask::Write) != os::PollEventMask::None;
                        bool has_err   = ((event.events) & os::PollEventMask::Error) != os::PollEventMask::None;
                        bool has_hup   = ((event.events) & os::PollEventMask::HangUp) != os::PollEventMask::None;

                        if (event.handle == in_s->socket) {
                            while (true) {
                                os::Handle client = os::socket_accept(in_s->socket);
                                if (os::is_zero_handle(client)) {
                                    break;
                                }

                                if (in_s->stopping || in_s->stats.active_connections >= MAX_CONCURRENT_CONNECTIONS) {
                                    in_s->stats.dropped_connections++;
                                    os::socket_close(client);
                                    continue;
                                }

                                os::socket_set_option(client, os::SocketOption::NonBlocking, true);
                                os::socket_set_option(client, os::SocketOption::NoDelay, true);
                                os::poll_unblock_on(*in_s->poll, client, SocketListenerState::CLIENT_EVENTS);
                                open_connection(*in_s, in_handler, client);
                            }
                            continue;
                        }

                        Connection* conn = find(in_s->client_to_connection, event.handle);
                        if (conn == nullptr || conn->closed) {
                            continue;
                        }

                        if (has_err || has_hup) {
                            hang_up(*in_s, *conn);
                            continue;
                        }

                        // @note an edge with no waiter is dropped safely: the coroutine retries
                        // the socket call before it next waits
                        if (has_read) {
                            complete(conn->read_waiter, Error::None);
                        }
                        if (has_write) {
                            complete(conn->write_waiter, Error::None);
                        }
                    }
                }
            },
            .on_block = aio::OnBlockFunctor{[in_s]() {
                retire_closed(in_s->client_to_connection, in_s->closed);
                close_finished(*in_s);
            }}
        };
    }
}
