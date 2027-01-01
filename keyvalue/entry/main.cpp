#include <plexdb/macros/macros.h>
#include <plexdb/support/tracy/tracy.hpp>
#include <coroutine>
#include <signal.h>

import plexdb.base;
import plexdb.debug;
import plexdb.expected;
import plexdb.net.ipv4;
import plexdb.os;
import plexdb.event_loop;
import plexdb.argparse;
import plexdb.tagged_union;
import plexdb.threads;
import plexdb.arena;

import keyvalue.engine;
import keyvalue.resp;

using namespace plexdb;
using namespace keyvalue;

os::Notifier                 g_signal_notifier{};
static volatile sig_atomic_t g_signal_count = 0;

struct Options {
    os::IPv4Address listen_address;
    U16             port      = 0;
    bool            use_uring = true;
    bool            in_memory = false;
    AutoString8     db_path; // empty when in memory
};

// the options, or the code to exit with after printing help or an error
static Expected<Options, int> parse_options(int argc, char* argv[]);
static void                   assert_handler(const char* msg, const char* file_name, const char* function_name, unsigned line_number);
static void                   crash_handler(int signal_number);
static void                   signal_handler(int);

int main(int argc, char* argv[]) {
    threads::Context main_thread_ctx{.arenas = {}, .is_main = true};
    threads::equip(&main_thread_ctx);

    set_assert_handler(assert_handler);
    os::signal_register_crash(crash_handler);
    os::signal_ignore_pipe();
    os::signal_ignore_reload();
    os::signal_register_kill(signal_handler);

    auto options = parse_options(argc, argv);
    if (!options) {
        return options.error();
    }

    EventLoop loop;
    auto      on_ready = [&options]() {
        println("listening on port ", to_str(options->port), " (RESP)");
    };
    event_loop::Interrupt interrupt{loop, g_signal_notifier};

    if (options->in_memory) {
        engine::InMemoryEngine engine{};
        Optional<String8>      err = resp::run(options->listen_address, options->port, engine, on_ready, options->use_uring, interrupt, loop);
        if (err) {
            println(*err);
            return 1;
        }
    } else {
        assert_not_implemented("persistent engine");
    }

    println("shutting down");
    return 0;
}

static Expected<Options, int> parse_options(int argc, char* argv[]) {
    auto arg_parser = argparse::create_parser("resp", "Redis serialization protocol (RESP) compatible key-value server");

    U64 port_arg      = argparse::add_option(arg_parser, "--port", "-p", "TCP port to listen on", "6379");
    U64 address_arg   = argparse::add_option(arg_parser, "--listen-address", "-l", "IPv4 address to listen on", "127.0.0.1");
    U64 no_uring_arg  = argparse::add_flag(arg_parser, "--no-uring", "-U", "Disable io_uring and use synchronous socket I/O");
    U64 in_memory_arg = argparse::add_flag(arg_parser, "--in-memory", "", "Run without persistence (no database file)");
    U64 path_arg      = argparse::add_optional_positional(arg_parser, "path", "Database file path (required without --in-memory)");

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

    bool    in_memory = argparse::has_flag(args, in_memory_arg);
    String8 db_path   = argparse::get_optional_positional(args, path_arg);

    if (!in_memory && db_path.length == 0) {
        println("error: database path required (or use --in-memory)");
        argparse::print_help(arg_parser);
        return Unexpected{1};
    }

    U16                       port           = u16_from_str(argparse::get_option(args, port_arg));
    Optional<os::IPv4Address> listen_address = net::parse_ipv4(argparse::get_option(args, address_arg));
    if (!listen_address) {
        println("Invalid listen address");
        return Unexpected{1};
    }
    if (port == 0) {
        println("Invalid port");
        return Unexpected{1};
    }

    return Options{
        .listen_address = *listen_address,
        .port           = port,
        .use_uring      = !argparse::has_flag(args, no_uring_arg),
        .in_memory      = in_memory,
        .db_path        = AutoString8(db_path),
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

static void crash_handler(int signal_number) {
    // @note reporting can deadlock if the crash was inside the allocator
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
