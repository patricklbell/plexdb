module;
#include <coroutine>

module plexdb.tcp;

import plexdb.aio;
import plexdb.base;
import plexdb.coroutine;
import plexdb.os;
import plexdb.tagged_union;
import plexdb.tcp.detail;

namespace plexdb::tcp {
    Optional<String8> listen(TcpServer& server, os::IPv4Address address, U16 port) {
        {
            // @note ReusePort below is for listeners of our own threads, but other processes can set
            // it too. This socket does not, so it cannot bind while anyone listens on the port
            os::Socket probe{os::socket_open()};
            if (!probe || !os::socket_set_option(probe, os::SocketOption::Reuse, true)) {
                return {"failed to open server socket"};
            }
            if (!os::socket_bind(probe, address, port)) {
                return {"failed to bind server socket"};
            }
        }

        os::Socket socket{os::socket_open()};
        if (!socket) {
            return {"failed to open server socket"};
        }
        if (!os::socket_set_option(socket, os::SocketOption::Reuse, true) || !os::socket_set_option(socket, os::SocketOption::ReusePort, true)) {
            return {"failed to set reuse on server socket"};
        }
        if (!os::socket_bind(socket, address, port)) {
            return {"failed to bind server socket"};
        }
        if (!os::socket_listen(socket, 128)) {
            return {"failed to listen on server socket"};
        }
        server.socket = move(socket);
        visit(server.state, [&server](auto& state) { start_accepting(state, server.socket); });
        return {};
    }

    coroutine::Task<> serve_until(TcpServer& server, aio::Interrupt& interrupt) {
        co_await aio::wait(interrupt);
        visit(server.state, [](auto& state) { stop_accepting_and_close_all(state); });
    }
}
