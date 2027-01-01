#include <plexdb/macros/macros.h>
#include <plexdb/support/tracy/tracy.hpp>
#include <coroutine>
#include <signal.h>

import plexdb.base;
import plexdb.coroutine;
import plexdb.debug;
import plexdb.net.ipv4;
import plexdb.os;
import plexdb.os.uring;
import plexdb.tagged_union;
import plexdb.pager;
import plexdb.tcp;
import plexdb.support.openssl.tls;
import plexdb.argparse;
import plexdb.threads;
import plexdb.arena;
import plexdb.aio;
import plexdb.event_loop;
import plexdb.thread_worker;
import plexdb.dynamic.tagged_union;
import plexdb.expected;

import cql.engine;
import cql.column_types;
import cql.prepared;
import cql.native;

using namespace cql;
using namespace cql::column_types;
using namespace plexdb;

os::Notifier                 g_signal_notifier{};
static volatile sig_atomic_t g_signal_count = 0;

struct Options {
    AutoString8             db_path;
    os::IPv4Address         listen_address;
    U16                     port      = 0;
    bool                    use_uring = true;  // for the network
    bool                    sync_io   = false; // file I/O blocks the event loop
    U64                     max_connection_requests;
    U64                     max_requests;
    AutoString8             auth_file; // empty: no authentication
    AutoString8             tls_cert;  // empty: no TLS
    AutoString8             tls_key;
    pager::Config           pager;
    uring::IOBudgetOverride network_budget;
    uring::IOBudgetOverride file_budget;
};

// the options, or the code to exit with after printing help or an error
static Expected<Options, int> parse_options(int argc, char* argv[]);
static void                   assert_handler(const char* msg, const char* file_name, const char* function_name, unsigned line_number);
static void                   crash_handler(os::Signal signal);
static void                   signal_handler(os::Signal);
static aio::FileIOContext     create_file_io_context(TaggedUnion<uring::Ring, os::AIOContext>& resource, arena::Arena& arena, EventLoop& loop, bool sync_io, uring::IOBudgetOverride file_budget_override = {});

int main(int argc, char* argv[]) {
    plexdb::threads::Context main_thread_ctx{.arenas = {}, .is_main = true};
    plexdb::threads::equip(&main_thread_ctx);

    set_assert_handler(assert_handler);

    os::signal_register_crash(crash_handler);
    os::signal_register_kill(signal_handler);
    os::signal_ignore_pipe();
    os::signal_ignore_reload();

    auto options = parse_options(argc, argv);
    if (!options) {
        return options.error();
    }

    native::ServerConfig server_config{};
    server_config.max_in_flight_per_connection = options->max_connection_requests;
    server_config.max_in_flight                = options->max_requests;
    if (options->auth_file.length > 0) {
        auto credentials = native::load_credentials(options->auth_file);
        if (!credentials) {
            println(credentials.error());
            return 1;
        }
        server_config.credentials = move(*credentials);
        println("authentication enabled for ", to_str(server_config.credentials.length), " user(s)");
    }

    Optional<support::tls::ServerContext> tls;
    if (options->tls_cert.length > 0) {
        auto context = support::tls::create_server_context(options->tls_cert, options->tls_key);
        if (!context) {
            println(context.error());
            return 1;
        }
        tls.emplace(move(*context));
        server_config.tls = &*tls;
        println("TLS enabled");
    }

    int       exit_code = 0;
    EventLoop loop;
    {
        threads::Scope                           scratch = threads::scratch();
        TaggedUnion<uring::Ring, os::AIOContext> file_io_resource;
        aio::FileIOContext                       file_io_ctx = create_file_io_context(file_io_resource, *scratch.arena, loop, options->sync_io, options->file_budget);

        os::File db_file{os::file_open(options->db_path)};
        if (!db_file) {
            println("error: cannot open \"", options->db_path, "\"");
            return 1;
        }
        if (!os::file_try_lock(db_file)) {
            println("error: database \"", options->db_path, "\" is in use by another process");
            return 1;
        }

        os::File wal1{os::file_open(options->db_path + ".wal1"_as)};
        os::File wal2{os::file_open(options->db_path + ".wal2"_as)};
        if (!wal1 || !wal2) {
            println("error: cannot open the WAL files of \"", options->db_path, "\"");
            return 1;
        }
        AutoString8 pid_file_path = options->db_path + ".pid"_as;
        {
            os::File    pid_file{os::file_open(pid_file_path, os::AccessFlags(os::READ | os::WRITE | os::TRUNCATE))};
            AutoString8 pid_str = to_str(os::get_process_info()->pid);
            os::file_write(pid_file, {.start = 0, .end = pid_str.length}, pid_str.c_str);
        }

        os::file_try_disable_cow(wal1);
        os::file_try_disable_cow(wal2);
        // @note before opening: a durable database header must never name a WAL file whose directory
        // entry is not
        os::directory_sync_parent(options->db_path);

        Pager               pager;
        pager::PagerOptions pager_options{
            .db     = db_file,
            .wal    = {wal1, wal2},
            .config = options->pager,
        };
        ThreadWorker     worker{loop};
        engine::Database database{
            .pager   = &pager,
            .schemas = {},
            .roles   = {},
            .node    = {.address = options->listen_address, .native_port = options->port},
            .traces  = {},
            .worker  = &worker,
        };
        prepared::PreparedCache prepared_statements;

        auto open_database = [&]() -> coroutine::Task<> {
            if (co_await pager::open(pager, file_io_ctx, pager_options)) {
                co_await engine::create_database(pager);
                println("created new database \"", options->db_path, "\"");
            }
            co_await engine::load_database(database);
            co_await native::create_login_roles(database, server_config);
            co_await pager::wait_idle(pager);
        };
        event_loop::run(loop, open_database());

        native::SchemaChangeSubscribers subscribers;
        native::RequestTasks            requests;
        native::RequestSlots            request_slots{.limit = server_config.max_in_flight};
        auto                            handle_connection = [&](const tcp::Request& req) {
            return native::handle_connection(database, prepared_statements, server_config, subscribers, requests, request_slots, req);
        };
        auto tcp_server = tcp::create_tcp_server(&handle_connection, loop, options->use_uring, options->network_budget);

        auto serve = [&]() -> coroutine::Task<> {
            if (auto error = tcp::listen(tcp_server, options->listen_address, options->port)) {
                println(*error);
                exit_code = 1;
            } else {
                println("listening on port ", to_str(options->port));
                co_await event_loop::wait(loop, g_signal_notifier);
                co_await tcp::close(tcp_server);
                co_await coroutine::join(requests);
            }
            co_await pager::close(pager);
        };
        event_loop::run(loop, serve());

        os::file_delete(pid_file_path);
    }

    println("shutting down");

    return exit_code;
}

static Expected<Options, int> parse_options(int argc, char* argv[]) {
    auto arg_parser = argparse::create_parser("cql", "Object store database server");

    U64 db_path_arg        = argparse::add_positional(arg_parser, "db_path", "Path to the database file");
    U64 port_arg           = argparse::add_option(arg_parser, "--port", "-p", "TCP port to listen on", "9042");
    U64 listen_address_arg = argparse::add_option(
        arg_parser, "--listen-address", "-l", "IPv4 address to listen on, which system.local reports to clients",
        "127.0.0.1"
    );
    U64 checkpoint_interval_arg = argparse::add_option(
        arg_parser, "--checkpoint-interval", "-c",
        "Maximum number of write transactions between checkpoints, whatever the WAL holds (default: no limit)", ""
    );
    U64 checkpoint_wal_bytes_arg = argparse::add_option(
        arg_parser, "--checkpoint-wal-bytes", "", "Bytes of WAL that start a checkpoint", "50331648"
    );
    U64 page_cache_pages_arg = argparse::add_option(
        arg_parser, "--page-cache-pages", "", "Maximum number of cached page versions", "65536"
    );
    U64 max_connection_requests_arg = argparse::add_option(
        arg_parser, "--max-connection-requests", "", "Maximum requests of one connection executing concurrently", "128"
    );
    U64 max_requests_arg = argparse::add_option(
        arg_parser, "--max-requests", "", "Maximum requests of all connections executing concurrently", "1024"
    );
    U64 no_uring_arg          = argparse::add_flag(arg_parser, "--no-uring", "-U", "Disable io_uring and use synchronous socket I/O");
    U64 sync_io_arg           = argparse::add_flag(arg_parser, "--sync-io", "", "Block the server on each file read, write and sync, one at a time (for debugging and tracing)");
    U64 wal_initial_bytes_arg = argparse::add_option(
        arg_parser, "--wal-initial-bytes", "",
        "WAL size preallocated on create; it doubles whenever a commit does not fit", "4194304"
    );
    U64 auth_file_arg = argparse::add_option(
        arg_parser, "--auth-file", "-a",
        "Enable PasswordAuthenticator; each 'username:password' line of the file becomes a superuser role unless it exists",
        ""
    );

    U64 tls_cert_arg = argparse::add_option(
        arg_parser, "--tls-cert", "", "PEM file with the server's certificate chain; clients must then use TLS", ""
    );
    U64 tls_key_arg = argparse::add_option(arg_parser, "--tls-key", "", "PEM file with the certificate's private key", "");

    U64 net_buffer_size_arg   = argparse::add_option(arg_parser, "--net-buffer-size", "", "Override io_uring network ring buffer size in bytes");
    U64 net_buffer_count_arg  = argparse::add_option(arg_parser, "--net-buffer-count", "", "Override io_uring network ring buffer count");
    U64 net_queue_depth_arg   = argparse::add_option(arg_parser, "--net-queue-depth", "", "Override io_uring network ring queue depth");
    U64 file_buffer_size_arg  = argparse::add_option(arg_parser, "--file-buffer-size", "", "Override io_uring file ring buffer size in bytes");
    U64 file_buffer_count_arg = argparse::add_option(arg_parser, "--file-buffer-count", "", "Override io_uring file ring buffer count");
    U64 file_queue_depth_arg  = argparse::add_option(arg_parser, "--file-queue-depth", "", "Override io_uring file ring queue depth");

    auto args = argparse::parse(arg_parser, argc, argv);
    if (args.help_requested) {
        argparse::print_help(arg_parser);
        return Unexpected{0};
    }
    if (!args.ok) {
        println(args.error);
        argparse::print_help(arg_parser);
        return Unexpected{1};
    }

    auto text = [&args](U64 option) {
        return argparse::get_option(args, option);
    };
    auto optional_u64 = [&text](U64 option) -> Optional<U64> {
        return text(option).length > 0 ? Optional<U64>{u64_from_str(text(option))} : Optional<U64>{};
    };
    auto optional_u32 = [&text](U64 option) -> Optional<U32> {
        return text(option).length > 0 ? Optional<U32>{u32_from_str(text(option))} : Optional<U32>{};
    };

    Optional<os::IPv4Address> listen_address      = net::parse_ipv4(text(listen_address_arg));
    Optional<U64>             checkpoint_interval = optional_u64(checkpoint_interval_arg);
    U16                       port                = u16_from_str(text(port_arg));
    if (!listen_address) {
        println("Invalid listen address");
        return Unexpected{1};
    }
    if (port == 0) {
        println("Invalid port");
        return Unexpected{1};
    }
    if ((text(tls_cert_arg).length > 0) != (text(tls_key_arg).length > 0)) {
        println("--tls-cert and --tls-key must be given together");
        return Unexpected{1};
    }

    return Options{
        .db_path                 = AutoString8(argparse::get_positional(args, db_path_arg)),
        .listen_address          = *listen_address,
        .port                    = port,
        .use_uring               = !argparse::has_flag(args, no_uring_arg),
        .sync_io                 = argparse::has_flag(args, sync_io_arg),
        .max_connection_requests = u64_from_str(text(max_connection_requests_arg)),
        .max_requests            = u64_from_str(text(max_requests_arg)),
        .auth_file               = AutoString8(text(auth_file_arg)),
        .tls_cert                = AutoString8(text(tls_cert_arg)),
        .tls_key                 = AutoString8(text(tls_key_arg)),
        .pager                   = {
                                    .checkpoint_wal_bytes = u64_from_str(text(checkpoint_wal_bytes_arg)),
                                    .checkpoint_interval  = checkpoint_interval ? *checkpoint_interval : MAX_U64,
                                    .page_cache_pages     = u64_from_str(text(page_cache_pages_arg)),
                                    .wal_initial_bytes    = u64_from_str(text(wal_initial_bytes_arg)),
                                    },
        .network_budget = {
                                    .buffer_size  = optional_u64(net_buffer_size_arg),
                                    .buffer_count = optional_u32(net_buffer_count_arg),
                                    .queue_depth  = optional_u32(net_queue_depth_arg),
                                    },
        .file_budget = {
                                    .buffer_size  = optional_u64(file_buffer_size_arg),
                                    .buffer_count = optional_u32(file_buffer_count_arg),
                                    .queue_depth  = optional_u32(file_queue_depth_arg),
                                    },
    };
}

static void assert_handler(const char* msg, const char* file_name, const char* function_name, unsigned line_number) {
    debug::write_stderr("Assert failed \"%s\" at %s in %s:%u\n", msg, function_name, file_name, line_number);
    debug::write_stack_stderr(1);
    debug::write_async_stack_stderr();
#if PLEXDB_DEBUG
    // @note the trap must reach the debugger or core dump, not the crash handler
    os::signal_reset_crash();
    PLEXDB_TRAP;
#else
    os::process_exit(1);
#endif
}

static void crash_handler(os::Signal signal) {
    // @note protects from deadlock if the crash is inside the handler
    os::process_exit_after(5);
    debug::write_stderr("Fatal signal: %s\n", os::signal_name(signal));
    debug::write_stack_stderr(1);
    debug::write_async_stack_stderr();
    // @note the crash handler is one-shot, so this takes the default action even if the signal
    // was sent rather than raised by a fault
    os::signal_raise(signal);
}

static void signal_handler(os::Signal) {
    g_signal_count += 1;
    if (g_signal_count > 1) {
        os::process_exit(1);
    }
    os::signal_notify_safe(g_signal_notifier);
}

static aio::FileIOContext create_file_io_context(TaggedUnion<uring::Ring, os::AIOContext>& resource, arena::Arena& arena, EventLoop& loop, bool sync_io, uring::IOBudgetOverride file_budget_override) {
    if (sync_io) {
        println("file I/O: synchronous");
        return aio::create_sync_file_io_context();
    }

    if (uring::get_ring_settings().available) {
        U64                 page_size = os::get_system_info()->page_size;
        uring::FileIOBudget budget    = uring::compute_file_io_budget(page_size, file_budget_override);
        if (budget.buffer_count > 0 && budget.buffer_size > 0) {
            uring::Ring ring{os::zero_handle(), budget.queue_depth, budget.buffer_size, budget.buffer_count};
            if (ring && !os::is_zero_handle(ring.event_fd)) {
                resource = plexdb::move(ring);
                println("file I/O: io_uring, ", to_str(budget.buffer_count), " buffers of ", to_str(budget.buffer_size), " bytes");
                return aio::create_uring_async_file_io_context(&get<uring::Ring>(resource), arena, loop);
            }
        }
    }

    os::Handle notifier = os::aio_notifier_create();
    if (!os::is_zero_handle(notifier)) {
        os::AIOContext aio_ctx{128, notifier};
        if (aio_ctx) {
            resource = plexdb::move(aio_ctx);
            println("file I/O: linux aio");
            return aio::create_aio_async_file_io_context(&get<os::AIOContext>(resource), arena, loop);
        }
    }

    println("file I/O: synchronous, no asynchronous backend is available");
    return aio::create_sync_file_io_context();
}
