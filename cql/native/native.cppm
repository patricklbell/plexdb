module;
#include <plexdb/macros/macros.h>
#include <plexdb/support/tracy/tracy.hpp>
#include <coroutine>

export module cql.native;

import plexdb.base;
import plexdb.os;
import plexdb.os.uring;
import plexdb.aio;
import plexdb.aio.worker;
import plexdb.dynamic.containers;
import plexdb.pager;
import plexdb.coroutine;
import plexdb.support.openssl.tls;
import plexdb.tcp;

import cql.engine;
import cql.prepared;

export import cql.native.auth;

using namespace plexdb;
using namespace cql;

export namespace cql::native {
    struct ServerConfig {
        // @note empty disables authentication
        DynamicArray<AuthCredential> credentials;
        // requests of one connection running at once; reading stops while the limit is reached
        U64 max_in_flight_per_connection = 128;
        // clients must then use TLS
        const support::tls::ServerContext* tls = nullptr;
    };
}

namespace cql::native {
    struct ConnectionState;
    // connections that REGISTERed for SCHEMA_CHANGE events
    using SchemaChangeSubscribers = DynamicArray<ConnectionState*>;
    // requests and event sends, which may outlive their connection
    using RequestTasks = coroutine::JobSet;

    coroutine::Task<void> handle_connection(
        engine::Database& database, prepared::PreparedCache& cache, const ServerConfig& config,
        SchemaChangeSubscribers& subscribers, RequestTasks& requests, const tcp::Request& req
    );

    // each credential becomes a superuser role that may log in, unless a role of its name exists
    coroutine::Task<void> create_login_roles(engine::Database& database, const ServerConfig& config);
}

export namespace cql::native {
    template<typename F>
    concept OnReady = requires(F f) { f(); };

    Optional<String8> run(
        U16 port, engine::Database& database, prepared::PreparedCache& cache,
        const OnReady auto& on_ready_callback, bool use_uring,
        aio::EventConsumer& file_io_consumer, aio::Interrupt& interrupt, os::Poll& io_poll,
        uring::IOBudgetOverride network_override = {},
        const ServerConfig&     config           = {}
    ) {
        SchemaChangeSubscribers subscribers;
        RequestTasks            requests;
        const auto              connection_handler = [&database, &cache, &config, &subscribers, &requests](const tcp::Request& req) -> coroutine::Task<> {
            ZoneScopedN("request");
            co_await handle_connection(database, cache, config, subscribers, requests, req);
            co_return;
        };

        {
            os::Socket socket{os::socket_open()};
            if (!socket) {
                return {"failed to open server socket"};
            }
            if (!os::socket_set_option(socket, os::SocketOption::Reuse, true)) {
                return {"failed to set reuse on server socket"};
            }
            if (!os::socket_bind(socket, database.node.address, port)) {
                return {"failed to bind server socket"};
            }
            if (!os::socket_listen(socket, 128)) {
                return {"failed to listen on server socket"};
            }

            aio::run(io_poll, create_login_roles(database, config), file_io_consumer, interrupt.consumer);
            auto tcp_server = tcp::create_tcp_server(socket, &connection_handler, io_poll, use_uring, network_override);

            on_ready_callback();

            aio::EventConsumer  no_worker{};
            aio::EventConsumer& worker_consumer = database.worker != nullptr ? database.worker->consumer : no_worker;
            auto                serve           = [&]() -> coroutine::Task<> {
                co_await tcp::serve_until(tcp_server, interrupt);
                // @note no client can hold these up: they no longer have a connection to send on
                co_await coroutine::join(requests);
                co_await pager::wait_idle(*database.pager);
            };
            aio::run(io_poll, serve(), file_io_consumer, worker_consumer, interrupt.consumer, tcp_server.consumer);
        }

        return {};
    }
}
