module;
#include <coroutine>

module plexdb.tcp;

import plexdb.aio;
import plexdb.base;
import plexdb.coroutine;
import plexdb.tagged_union;
import plexdb.tcp.detail;

namespace plexdb::tcp {
    coroutine::Task<> serve_until(TcpServer& server, aio::Interrupt& interrupt) {
        co_await aio::wait(interrupt);
        visit(server.state, [](auto& state) { stop_accepting_and_close_all(state); });
    }
}
