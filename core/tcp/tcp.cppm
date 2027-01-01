module;
#include <coroutine>

export module plexdb.tcp;

import plexdb.os;
import plexdb.os.uring;
import plexdb.aio;
import plexdb.base;
import plexdb.arena;
import plexdb.coroutine;
import plexdb.plugin;
import plexdb.tagged_union;

import plexdb.tcp.detail;

export import plexdb.tcp.types;

using namespace plexdb;

namespace plexdb::tcp {
    plugin::Producer producer{"plexdb::tcp"};
}

export namespace plexdb::tcp {
    // @note non-movable: EventConsumer holds raw pointers into state
    struct TcpServer {
        os::Socket                                           socket; // once listen() succeeds
        TaggedUnion<UringListenerState, SocketListenerState> state;
        aio::EventConsumer                                   consumer;
        Stats*                                               stats;

        TcpServer(const TcpServer&)            = delete;
        TcpServer& operator=(const TcpServer&) = delete;
        TcpServer(TcpServer&&)                 = delete;
        TcpServer& operator=(TcpServer&&)      = delete;

        TcpServer(UringListenerState s, const ConnectionHandler auto* in_handler, os::Poll& poll)
            : state(move(s)) {
            consumer = create_uring_consumer(&get<UringListenerState>(state), in_handler, poll);
            stats    = &get<UringListenerState>(state).stats;
        }

        TcpServer(SocketListenerState s, const ConnectionHandler auto* in_handler, os::Poll& poll)
            : state(move(s)) {
            consumer = create_socket_consumer(&get<SocketListenerState>(state), in_handler, poll);
            stats    = &get<SocketListenerState>(state).stats;
        }
    };

    // binds to the address and starts accepting connections, or returns why it cannot
    Optional<String8> listen(TcpServer& server, os::IPv4Address address, U16 port);

    // serves connections until the interrupt fires, then closes every connection. Their handlers
    // are cancelled, and other coroutines waiting to send on one are told that it is closed
    coroutine::Task<> serve_until(TcpServer& server, aio::Interrupt& interrupt);

    // accepts nothing before listen()
    // @note relies on copy elision
    TcpServer create_tcp_server(
        const ConnectionHandler auto* in_handler,
        os::Poll&                     poll,
        bool                          try_uring        = true,
        uring::IOBudgetOverride       network_override = {}
    ) {
        if (try_uring) {
            uring::NetworkIOBudget budget = uring::compute_network_io_budget(network_override);
            if (budget.buffer_count > 0 && budget.buffer_size > 0) {
                uring::Ring ring{os::zero_handle(), budget.queue_depth, budget.buffer_size, budget.buffer_count, uring::RingBuffers::Provided};
                if (ring && !os::is_zero_handle(ring.event_fd)) {
                    return TcpServer{UringListenerState{move(ring)}, in_handler, poll};
                }
            }
        }

        plugin::message(producer, plugin::Level::Warn, "io_uring not available, falling back to async sockets");
        return TcpServer{
            SocketListenerState{&poll},
            in_handler, poll
        };
    }
}

export namespace plexdb {
    AutoString8 to_str(const tcp::Stats& s);
}
