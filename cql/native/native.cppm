module;
#include <plexdb/macros/macros.h>
#include <plexdb/support/tracy/tracy.hpp>
#include <coroutine>

export module cql.native;

import plexdb.base;
import plexdb.os;
import plexdb.os.uring;
import plexdb.aio;
import plexdb.dynamic.containers;
import plexdb.btree;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;
import plexdb.coroutine;
import plexdb.tcp;
import plexdb.pager;

import cql.crc;
import cql.parsers;
import cql.column_types;
import cql.engine;
import cql.prepared;
import cql.engine.language.types;
import cql.engine.language.column_value;
import cql.engine.language.statements;
import cql.engine.language.evaluator;
import cql.engine.storage.io;
import cql.native.wire;
import cql.log;
import cql.lz4;

import xxhash;
export import cql.native.protocol;
export import cql.native.auth;
export import cql.native.connection;
export import cql.native.decode;
export import cql.native.framing;
export import cql.native.encode;

using namespace plexdb;
using namespace cql;
using namespace cql::column_types;

export namespace cql::native {
    coroutine::Task<void> handle_connection(engine::Database& database, prepared::PreparedCache& cache, const ServerConfig& config, SchemaChangeSubscribers& subscribers, RequestTasks& requests, const tcp::Request& req);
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
        // @note declared before the listener: connections and their requests are torn down first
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
            if (!os::socket_bind(socket, port)) {
                return {"failed to bind server socket"};
            }
            if (!os::socket_listen(socket, 128)) {
                return {"failed to listen on server socket"};
            }

            auto tcp_server = tcp::create_tcp_server(socket, &connection_handler, io_poll, use_uring, network_override);

            on_ready_callback();

            aio::run(io_poll, coroutine::wait(interrupt.fired), file_io_consumer, interrupt.consumer, tcp_server.consumer);
        }

        return {};
    }
}
