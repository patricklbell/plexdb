module;
#include <coroutine>

module plexdb.tcp;

namespace plexdb::tcp {
    coroutine::Task<> serve_until(TcpServer& server, coroutine::Event& stop) {
        co_await coroutine::wait(stop);
        co_await visit(server.state, [](auto& state) { return close_listener(state); });
    }
}
