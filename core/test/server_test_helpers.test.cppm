export module plexdb.test.server_helpers;

import plexdb.base;
import plexdb.os;
import plexdb.event_loop;
import plexdb.threads;

using namespace plexdb;

export {
    // a port nothing on this machine was listening on when it was chosen
    inline U16 free_port() {
        os::Socket probe{os::socket_open()};
        bool       bound = os::socket_bind(probe, os::IPV4_LOOPBACK, 0);
        assert_true_always(bound, "bind to a port chosen by the OS");
        return os::socket_local_port(probe);
    }

    // Launch client_fn on a background thread and server_fn on the calling
    // (main) thread. client_fn receives the interrupt notifier and must call
    // os::signal_notify_safe(interrupt) when done. server_fn receives
    // (on_ready, interrupt, loop) — it should call on_ready() once the
    // server is accepting, and stop when interrupt fires.
    template<typename ClientFn, typename ServerFn>
    void run_server_test(const char* thread_name, ClientFn&& client_fn, ServerFn&& server_fn) {
        os::Notifier       interrupt{};
        threads::Semaphore ready{0};

        threads::Thread client_thread = threads::launch(thread_name, [&]() {
            ready.wait();
            client_fn(interrupt);
        });

        EventLoop             loop;
        event_loop::Interrupt server_interrupt{loop, interrupt};
        server_fn([&ready]() { ready.signal(); }, server_interrupt, loop);
    }
}
