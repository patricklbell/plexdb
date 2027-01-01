module;
#include <coroutine>

export module keyvalue.resp;

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.tcp;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import keyvalue.parsers;
import keyvalue.engine;
import keyvalue.log;
import keyvalue.resp.protocol;

using namespace plexdb;
using namespace plexdb::tcp;

export namespace keyvalue::resp {
    template<typename F>
    concept OnReady = requires(F f) { f(); };

    Optional<String8> run(
        os::IPv4Address     address,
        U16                 port,
        Engine auto&        engine,
        const OnReady auto& on_ready_callback,
        bool                use_uring,
        aio::Interrupt&     interrupt,
        os::Poll&           io_poll
    ) {
        S64 active_connections = 0;

        const auto connection_handler = [&engine, &active_connections](const tcp::Request& req)
            -> coroutine::Task<> {
            log::db_connection_count(++active_connections);
            DynamicArray<U8> read_buf{};
            DynamicArray<U8> write_buf{};

            while (true) {
                U64 consumed           = 0;
                auto [parse_res, stmt] = parsers::parse(read_buf.ptr, read_buf.length, &consumed);

                if (parse_res == parsers::ParseResult::Incomplete) {
                    if (co_await tcp::receive(req, read_buf) != Error::None) {
                        log::db_connection_count(--active_connections);
                        co_return;
                    }
                    continue;
                }

                if (parse_res == parsers::ParseResult::Error) {
                    clear(write_buf);
                    protocol::append_error(write_buf, "ERR", "Protocol error");
                    co_await tcp::send(req, write_buf.ptr, write_buf.length);
                    log::db_connection_count(--active_connections);
                    co_return;
                }

                clear(write_buf);

                S64                     t0     = os::monotonic_us();
                engine::ExecutionResult result = co_await engine::execute(engine, stmt);
                log::db_operation_duration(os::monotonic_us() - t0);

                bool keep_alive = protocol::encode_result(result, write_buf);

                if (write_buf.length > 0) {
                    keep_alive &= co_await tcp::send(req, write_buf.ptr, write_buf.length) == Error::None;
                }

                U64 remaining = read_buf.length - consumed;
                if (remaining > 0) {
                    os::memory_move(read_buf.ptr, read_buf.ptr + consumed, remaining);
                }
                resize(read_buf, remaining);

                if (!keep_alive) {
                    log::db_connection_count(--active_connections);
                    co_return;
                }
            }
        };

        {
            os::Socket socket{os::socket_open()};
            if (!socket) {
                return {"failed to open server socket"};
            }
            if (!os::socket_set_option(socket, os::SocketOption::Reuse, true)) {
                return {"failed to set reuse on server socket"};
            }
            if (!os::socket_bind(socket, address, port)) {
                return {"failed to bind server socket"};
            }
            if (!os::socket_listen(socket, 128)) {
                return {"failed to listen on server socket"};
            }
            log::db_connection_max(128);

            auto tcp_server = tcp::create_tcp_server(socket, &connection_handler, io_poll, use_uring);
            on_ready_callback();
            aio::run(io_poll, tcp::serve_until(tcp_server, interrupt.fired), interrupt.consumer, tcp_server.consumer);
        }

        return {};
    }
}
