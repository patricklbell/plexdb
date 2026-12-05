module;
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
        coroutine::cancel(conn.task);
        push_back(closed, client);
    }

    void close_connection(UringListenerState& s, Connection& conn) {
        os::Handle client = conn.client;
        s.stats.active_connections--;
        // @note cancels whatever is still in flight on the socket before closing it
        assert_true_always(uring::sqe_push_close(s.ring, client), "failed to submit io_uring close SQE");
        mark_closed(conn, s.closed, client);
    }

    void close_connection(SocketListenerState& s, Connection& conn) {
        os::Handle client = conn.client;
        os::poll_dont_unblock_on(*s.poll, client);
        os::socket_close(client);
        if (s.stats.active_connections > 0) {
            s.stats.active_connections--;
        }
        mark_closed(conn, s.closed, client);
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

    // @note after run() has returned: nothing resumes the coroutines woken here, so they see
    // ConnectionClosed only if their frames are not destroyed first
    UringListenerState::~UringListenerState() {
        if (ring) {
            for (auto& it : client_to_connection) {
                Connection& conn = it.second;
                if (!conn.closed) {
                    complete(conn.read_waiter, Error::ConnectionClosed);
                    complete(conn.write_waiter, Error::ConnectionClosed);
                    coroutine::cancel(conn.task);
                    uring::sqe_push_close(ring, it.first);
                }
            }
            uring::sqe_submit_non_blocking(ring);
        }
    }

    SocketListenerState::~SocketListenerState() {
        for (auto& it : client_to_connection) {
            Connection& conn = it.second;
            if (!conn.closed) {
                os::poll_dont_unblock_on(*poll, conn.client);
                os::socket_close(conn.client);
                complete(conn.read_waiter, Error::ConnectionClosed);
                complete(conn.write_waiter, Error::ConnectionClosed);
                coroutine::cancel(conn.task);
            }
        }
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
