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
import plexdb.support.openssl.tls;
import plexdb.argparse;
import plexdb.threads;
import plexdb.arena;
import plexdb.aio;
import plexdb.aio.worker;
import plexdb.dynamic.tagged_union;

import cql.engine;
import cql.column_types;
import cql.prepared;
import cql.native;

using namespace cql;
using namespace cql::column_types;
using namespace plexdb;

os::Notifier                 g_signal_notifier{};
static volatile sig_atomic_t g_signal_count = 0;

static void                                         assert_handler(const char* msg, const char* file_name, const char* function_name, unsigned line_number);
static void                                         crash_handler(int signal_number);
static void                                         signal_handler(int);
static Pair<aio::FileIOContext, aio::EventConsumer> create_file_io_context(TaggedUnion<uring::Ring, os::AIOContext>& resource, arena::Arena& arena, os::Poll& poll, bool sync_io, uring::IOBudgetOverride file_budget_override = {});
static coroutine::Task<bool>                        open_database(
                           engine::Database& database, aio::FileIOContext& io, pager::PagerOptions options
                       );

int main(int argc, char* argv[]) {
    plexdb::threads::Context main_thread_ctx{.arenas = {}, .is_main = true};
    plexdb::threads::equip(&main_thread_ctx);

    set_assert_handler(assert_handler);

    os::signal_register_crash(crash_handler);
    os::signal_register_kill(signal_handler);
    os::signal_ignore_pipe();
    os::signal_ignore_reload();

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
    U64 group_commit_wait_arg = argparse::add_option(
        arg_parser, "--group-commit-wait-percent", "",
        "How long a commit may wait for others to share its WAL sync, as a percentage of the last sync's time (0: never)", "25"
    );
    U64 page_cache_pages_arg = argparse::add_option(
        arg_parser, "--page-cache-pages", "", "Maximum number of cached page versions", "65536"
    );
    U64 max_connection_requests_arg = argparse::add_option(
        arg_parser, "--max-connection-requests", "", "Maximum requests of one connection executing concurrently", "128"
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
        return 0;
    }
    if (!args.ok) {
        println(args.error);
        argparse::print_help(arg_parser);
        return 1;
    }

    String8                   db_path           = argparse::get_positional(args, db_path_arg);
    U16                       port              = u16_from_str(argparse::get_option(args, port_arg));
    U64                       page_cache_pages  = u64_from_str(argparse::get_option(args, page_cache_pages_arg));
    bool                      no_uring          = argparse::has_flag(args, no_uring_arg);
    bool                      sync_io           = argparse::has_flag(args, sync_io_arg);
    U64                       wal_initial_bytes = u64_from_str(argparse::get_option(args, wal_initial_bytes_arg));
    Optional<os::IPv4Address> listen_address    = net::parse_ipv4(argparse::get_option(args, listen_address_arg));
    if (!listen_address) {
        println("Invalid listen address");
        return 1;
    }
    if (port == 0) {
        println("Invalid port");
        return 1;
    }

    auto opt_u64_option = [&args](U64 option_arg) -> Optional<U64> {
        String8 value = argparse::get_option(args, option_arg);
        return value.length > 0 ? Optional<U64>{u64_from_str(value)} : Optional<U64>{};
    };
    auto opt_u32_option = [&args](U64 option_arg) -> Optional<U32> {
        String8 value = argparse::get_option(args, option_arg);
        return value.length > 0 ? Optional<U32>{u32_from_str(value)} : Optional<U32>{};
    };

    Optional<U64> checkpoint_interval = opt_u64_option(checkpoint_interval_arg);

    uring::IOBudgetOverride network_budget_override{
        .buffer_size  = opt_u64_option(net_buffer_size_arg),
        .buffer_count = opt_u32_option(net_buffer_count_arg),
        .queue_depth  = opt_u32_option(net_queue_depth_arg),
    };
    uring::IOBudgetOverride file_budget_override{
        .buffer_size  = opt_u64_option(file_buffer_size_arg),
        .buffer_count = opt_u32_option(file_buffer_count_arg),
        .queue_depth  = opt_u32_option(file_queue_depth_arg),
    };

    native::ServerConfig server_config{};
    server_config.max_in_flight_per_connection = u64_from_str(argparse::get_option(args, max_connection_requests_arg));
    if (String8 auth_file_path = argparse::get_option(args, auth_file_arg); auth_file_path.length > 0) {
        auto credentials = native::load_credentials(auth_file_path);
        if (!credentials) {
            println(credentials.error());
            return 1;
        }
        server_config.credentials = move(*credentials);
        println("authentication enabled for ", to_str(server_config.credentials.length), " user(s)");
    }

    Optional<support::tls::ServerContext> tls;
    String8                               tls_cert_path = argparse::get_option(args, tls_cert_arg);
    String8                               tls_key_path  = argparse::get_option(args, tls_key_arg);
    if ((tls_cert_path.length > 0) != (tls_key_path.length > 0)) {
        println("--tls-cert and --tls-key must be given together");
        return 1;
    }
    if (tls_cert_path.length > 0) {
        auto context = support::tls::create_server_context(tls_cert_path, tls_key_path);
        if (!context) {
            println(context.error());
            return 1;
        }
        tls.emplace(move(*context));
        server_config.tls = &*tls;
        println("TLS enabled");
    }

    os::Poll io_poll{};
    {
        threads::Scope                           scratch = threads::scratch();
        TaggedUnion<uring::Ring, os::AIOContext> file_io_resource;
        auto [file_io_ctx, file_io_consumer] = create_file_io_context(file_io_resource, *scratch.arena, io_poll, sync_io, file_budget_override);

        os::File db_file{os::file_open(db_path)};
        if (!db_file) {
            println("error: cannot open \"", db_path, "\"");
            return 1;
        }
        if (!os::file_try_lock(db_file)) {
            println("error: database \"", db_path, "\" is in use by another process");
            return 1;
        }

        os::File wal1{os::file_open(db_path + ".wal1"_as)};
        os::File wal2{os::file_open(db_path + ".wal2"_as)};
        if (!wal1 || !wal2) {
            println("error: cannot open the WAL files of \"", db_path, "\"");
            return 1;
        }
        AutoString8 pid_file_path = db_path + ".pid"_as;
        {
            os::File    pid_file{os::file_open(pid_file_path, os::AccessFlags(os::READ | os::WRITE | os::TRUNCATE))};
            AutoString8 pid_str = to_str(os::get_process_info()->pid);
            os::file_write(pid_file, {.start = 0, .end = pid_str.length}, pid_str.c_str);
        }

        os::file_try_disable_cow(wal1);
        os::file_try_disable_cow(wal2);
        // @note before opening: a durable database header must never name a WAL file whose directory
        // entry is not
        os::directory_sync_parent(db_path);

        Pager               pager;
        const pager::Config config{
            .checkpoint_wal_bytes      = u64_from_str(argparse::get_option(args, checkpoint_wal_bytes_arg)),
            .checkpoint_interval       = checkpoint_interval ? *checkpoint_interval : MAX_U64,
            .page_cache_pages          = page_cache_pages,
            .group_commit_wait_percent = u64_from_str(argparse::get_option(args, group_commit_wait_arg)),
            .wal_initial_bytes         = wal_initial_bytes,
        };
        pager::PagerOptions pager_options{
            .db     = db_file,
            .wal    = {wal1, wal2},
            .config = config,
        };
        aio::Worker      worker{io_poll};
        engine::Database database{
            .pager           = &pager,
            .schemas         = {},
            .roles           = {},
            .node            = {.address = *listen_address, .native_port = port},
            .timestamp_clock = {},
            .traces          = {},
            .worker          = &worker,
        };
        prepared::PreparedCache prepared_statements;

        if (aio::run(io_poll, open_database(database, file_io_ctx, pager_options), file_io_consumer)) {
            println("created new database \"", db_path, "\"");
        }

        auto on_ready = [&port]() {
            println("listening on port ", to_str(port));
        };
        aio::Interrupt    interrupt{g_signal_notifier, io_poll};
        Optional<String8> err = native::run(
            port, database, prepared_statements, on_ready, !no_uring,
            file_io_consumer, interrupt, io_poll, network_budget_override, server_config
        );
        if (err) {
            println(*err);
        }

        aio::run(io_poll, pager::close(pager), file_io_consumer);
        os::file_delete(pid_file_path);
    }

    println("shutting down");

    return 0;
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

static void crash_handler(int signal_number) {
    // @note protects from deadlock if the crash is inside the handler
    os::process_exit_after(5);
    debug::write_stderr("Fatal signal %d\n", signal_number);
    debug::write_stack_stderr(1);
    debug::write_async_stack_stderr();
    // @note the crash handler is one-shot, so this takes the default action even if the signal
    // was sent rather than raised by a fault
    os::signal_raise(signal_number);
}

static void signal_handler(int) {
    g_signal_count += 1;
    if (g_signal_count > 1) {
        os::process_exit(1);
    }
    os::signal_notify_safe(g_signal_notifier);
}

static Pair<aio::FileIOContext, aio::EventConsumer> create_file_io_context(TaggedUnion<uring::Ring, os::AIOContext>& resource, arena::Arena& arena, os::Poll& poll, bool sync_io, uring::IOBudgetOverride file_budget_override) {
    if (sync_io) {
        println("file I/O: synchronous");
        return {aio::create_sync_file_io_context(), aio::EventConsumer{}};
    }

    if (uring::get_ring_settings().available) {
        U64                 page_size = os::get_system_info()->page_size;
        uring::FileIOBudget budget    = uring::compute_file_io_budget(page_size, file_budget_override);
        if (budget.buffer_count > 0 && budget.buffer_size > 0) {
            uring::Ring ring{os::zero_handle(), budget.queue_depth, budget.buffer_size, budget.buffer_count};
            if (ring && !os::is_zero_handle(ring.event_fd)) {
                resource = plexdb::move(ring);
                println("file I/O: io_uring, ", to_str(budget.buffer_count), " buffers of ", to_str(budget.buffer_size), " bytes");
                return aio::create_uring_async_file_io_context(&get<uring::Ring>(resource), arena, poll);
            }
        }
    }

    os::Handle notifier = os::aio_notifier_create();
    if (!os::is_zero_handle(notifier)) {
        os::AIOContext aio_ctx{128, notifier};
        if (aio_ctx) {
            resource = plexdb::move(aio_ctx);
            println("file I/O: linux aio");
            return aio::create_aio_async_file_io_context(&get<os::AIOContext>(resource), arena, poll);
        }
    }

    println("file I/O: synchronous, no asynchronous backend is available");
    return {
        aio::create_sync_file_io_context(),
        aio::EventConsumer{}
    };
}

// opens the database, creating it when its file is empty; true when it created one
static coroutine::Task<bool> open_database(engine::Database& database, aio::FileIOContext& io, pager::PagerOptions options) {
    bool created = co_await pager::open(*database.pager, io, options);
    if (created) {
        co_await engine::create_database(*database.pager);
    }
    co_await engine::load_database(database);
    co_return created;
}
