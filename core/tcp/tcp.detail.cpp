module;
#include <coroutine>
#include <plexdb/macros/macros.h>

module plexdb.tcp.detail;

import plexdb.os;
import plexdb.os.uring;
import plexdb.base;
import plexdb.arena;
import plexdb.coroutine;
import plexdb.tcp.types;

namespace plexdb::tcp {
    // @note `client` is the map key: the connection's own handle is cleared once closed
    static void mark_closed(Connection& conn, DynamicArray<os::Handle>& closed, os::Handle client) {
        // other connections' coroutines may be waiting to send on this one
        complete(conn.read_waiter, Error::ConnectionClosed);
        complete(conn.write_waiter, Error::ConnectionClosed);
        conn.client = os::zero_handle();
        conn.closed = true;
        assert_true(!coroutine::running(conn.task), "connection closed while its handler runs");
        push_back(closed, client);
    }

    void close_connection(UringListenerState& s, Connection& conn) {
        os::Handle client = conn.client;
        s.stats.active_connections--;
        // @note cancels whatever is still in flight on the socket before closing it
        assert_true_always(uring::sqe_push_close(s.ring, client), "failed to submit io_uring close SQE");
        mark_closed(conn, s.closed, client);
        coroutine::wake_all(s.connection_closed);
    }

    void close_connection(SocketListenerState& s, Connection& conn) {
        os::Handle client = conn.client;
        os::poll_dont_unblock_on(*s.poll, client);
        os::socket_close(client);
        s.stats.active_connections--;
        mark_closed(conn, s.closed, client);
        coroutine::wake_all(s.connection_closed);
    }

    void retire_closed(ConnectionMap& map, DynamicArray<os::Handle>& closed) {
        for (os::Handle client : closed) {
            auto it = find_it(map, client);
            // @note reopened if its handle was reused meanwhile
            if (it != map.end() && it->second.closed) {
                remove_it(map, it);
            }
        }
        clear(closed);
    }

    // @note the kernel may still read a pending send's bytes: its completion wakes the sender
    void hang_up(UringListenerState&, Connection& conn) {
        conn.closing = true;
        os::socket_shutdown(conn.client);
    }

    void hang_up(SocketListenerState&, Connection& conn) {
        conn.closing = true;
        os::socket_shutdown(conn.client);
        complete(conn.read_waiter, Error::ConnectionClosed);
        complete(conn.write_waiter, Error::ConnectionClosed);
    }

    template<typename S>
    static coroutine::Task<> close_connections(S& s) {
        s.stopping = true;
        for (auto& it : s.client_to_connection) {
            if (!it.second.closed) {
                hang_up(s, it.second);
            }
        }
        while (s.stats.active_connections > 0) {
            co_await coroutine::wait(s.connection_closed);
        }
    }

    coroutine::Task<> close_listener(UringListenerState& s) {
        return close_connections(s);
    }

    coroutine::Task<> close_listener(SocketListenerState& s) {
        os::poll_dont_unblock_on(*s.poll, s.socket);
        return close_connections(s);
    }

    UringListenerState::~UringListenerState() {
        assert_true(stats.active_connections == 0, "server destroyed with open connections: stop it through serve_until");
    }

    SocketListenerState::~SocketListenerState() {
        assert_true(stats.active_connections == 0, "server destroyed with open connections: stop it through serve_until");
    }
}

namespace plexdb {
    AutoString8 to_str(const tcp::Stats& s) {
        AutoString8 res = "=== TCP Stats ===\n"_as;
        res += "Total connections: "_as + to_str(s.total_connections) + "\n";
        res += "Active connections: "_as + to_str(s.active_connections) + "\n";
        res += "Dropped connections: "_as + to_str(s.dropped_connections) + "\n";
        res += "Total bytes read: "_as + to_str(s.total_bytes_read) + " ("_as + to_str((F64)s.total_bytes_read / 1_mb) + "MB)\n";
        res += "Total bytes written: "_as + to_str(s.total_bytes_written) + " ("_as + to_str((F64)s.total_bytes_written / 1_mb) + "MB)\n";
        res += "================="_as;
        return res;
    }
}
