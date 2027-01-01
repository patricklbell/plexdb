#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <coroutine>
#include <atomic>
#include <vector>
#include <cstring>

import plexdb.base;
import plexdb.coroutine;
import plexdb.os;
import plexdb.threads;
import plexdb.test.server_helpers;
import plexdb.aio;
import plexdb.os.uring;
import plexdb.tcp;
import plexdb.tcp.detail;
import plexdb.tagged_union;

using namespace plexdb;
using namespace plexdb::os;
using namespace plexdb::tcp;

namespace {
    struct TestServer {
        Notifier           interrupt;
        threads::Semaphore listening{0};
        U16                port;

        TestServer(U16 p)
            : port(p) {
        }

        void listen(TcpServer& tcp) {
            REQUIRE(!tcp::listen(tcp, os::IPV4_LOOPBACK, port));
            listening.signal();
        }

        void stop() {
            signal_notify_safe(interrupt);
        }
    };

    coroutine::Task<> close_after(aio::Interrupt& interrupt, TcpServer& tcp) {
        co_await aio::wait(interrupt);
        co_await tcp::close(tcp);
    }
}

TEST_CASE("listen reports a port that is taken, and can try another", "[cql.tcp]") {
    bool try_uring = GENERATE(false, true);
    Poll poll{};
    auto handler = [](Request) -> coroutine::Task<> {
        co_return;
    };
    auto first  = create_tcp_server(&handler, poll, try_uring);
    auto second = create_tcp_server(&handler, poll, try_uring);
    U16  port   = free_port();
    REQUIRE(!tcp::listen(first, os::IPV4_LOOPBACK, port));
    CHECK(tcp::listen(second, os::IPV4_LOOPBACK, port));
    CHECK(!tcp::listen(second, os::IPV4_LOOPBACK, free_port()));
}

TEST_CASE("receives request", "[cql.tcp]") {
    bool       try_uring = GENERATE(false, true);
    TestServer server(free_port());

    threads::Semaphore done{0};
    AutoString8        received;

    threads::Thread client_thread = threads::launch("test-client", [&]() {
        server.listening.wait();
        {
            Socket client{socket_open()};
            CHECK(socket_connect(client, "127.0.0.1", server.port));
            socket_send_all(client, "HELLO", 5);
        }
        done.wait();
        server.stop();
    });

    Poll poll{};
    auto handler = [&](Request req) -> coroutine::Task<> {
        DynamicArray<U8> buf{};
        CHECK(co_await tcp::receive(req, buf) == Error::None);
        received = AutoString8{buf.ptr, buf.length};

        done.signal();
    };
    auto tcp = create_tcp_server(&handler, poll, try_uring);
    server.listen(tcp);
    aio::Interrupt interrupt{server.interrupt, poll};
    aio::run(poll, close_after(interrupt, tcp), tcp.consumer, interrupt.consumer);

    REQUIRE(received == "HELLO");
}

TEST_CASE("receives large request", "[cql.tcp]") {
    TestServer server(free_port());

    threads::Semaphore done{0};
    U64                total_received = 0;
    constexpr U64      DATA_SIZE      = 32 * 1024;

    threads::Thread client_thread = threads::launch("test-client", [&]() {
        server.listening.wait();
        {
            Socket client{socket_open()};
            CHECK(socket_connect(client, "127.0.0.1", server.port));
            std::vector<char> data(DATA_SIZE);
            for (U64 i = 0; i < DATA_SIZE; i++) {
                data[i] = (char)('A' + (i % 26));
            }
            socket_send_all(client, data.data(), data.size());
        }
        done.wait();
        server.stop();
    });

    Poll poll{};
    auto handler = [&](Request req) -> coroutine::Task<> {
        U64 total = 0;
        while (total < DATA_SIZE) {
            DynamicArray<U8> buf{};
            CHECK(co_await tcp::receive(req, buf) == Error::None);
            total += buf.length;
        }
        total_received = total;
        done.signal();
    };
    auto tcp = create_tcp_server(&handler, poll);
    server.listen(tcp);
    aio::Interrupt interrupt{server.interrupt, poll};
    aio::run(poll, close_after(interrupt, tcp), tcp.consumer, interrupt.consumer);

    REQUIRE(total_received >= DATA_SIZE);
}

TEST_CASE("handles multiple sequential connections", "[cql.tcp]") {
    TestServer server(free_port());

    threads::Semaphore connection_sem{0};
    std::atomic<int>   connection_count{0};
    constexpr int      NUM_CONNECTIONS = 5;

    threads::Thread client_thread = threads::launch("test-client", [&]() {
        server.listening.wait();
        for (int i = 0; i < NUM_CONNECTIONS; i++) {
            Socket client{socket_open()};
            CHECK(socket_connect(client, "127.0.0.1", server.port));
            auto msg = fmt("MSG%d", i);
            socket_send_all(client, msg, msg.length);
            connection_sem.wait();
        }
        server.stop();
    });

    Poll poll{};
    auto handler = [&](Request req) -> coroutine::Task<> {
        DynamicArray<U8> buf{};
        CHECK(co_await tcp::receive(req, buf) == Error::None);

        connection_count++;
        connection_sem.signal();
    };
    auto tcp = create_tcp_server(&handler, poll);
    server.listen(tcp);
    aio::Interrupt interrupt{server.interrupt, poll};
    aio::run(poll, close_after(interrupt, tcp), tcp.consumer, interrupt.consumer);

    REQUIRE(connection_count == NUM_CONNECTIONS);
}

TEST_CASE("handles concurrent connections", "[cql.tcp]") {
    TestServer server(free_port());

    threads::Semaphore request_sem{0};
    std::atomic<int>   request_count{0};
    constexpr int      NUM_CLIENTS = 4;

    threads::Thread client_thread = threads::launch("test-client", [&]() {
        server.listening.wait();
        threads::Thread clients[NUM_CLIENTS];
        for (int i = 0; i < NUM_CLIENTS; i++) {
            clients[i] = threads::launch("tcp-client", [&server, i]() {
                Socket client{socket_open()};
                if (socket_connect(client, "127.0.0.1", server.port)) {
                    char msg[16];
                    snprintf(msg, sizeof(msg), "CLIENT%d", i);
                    socket_send_all(client, msg, (int)strlen(msg));
                }
            });
        }
        for (auto& t : clients) {
            t = {};
        }
        for (int i = 0; i < NUM_CLIENTS; i++) {
            request_sem.wait();
        }
        server.stop();
    });

    Poll poll{};
    auto handler = [&](Request req) -> coroutine::Task<> {
        DynamicArray<U8> buf{};
        CHECK(co_await tcp::receive(req, buf) == Error::None);

        request_count++;
        request_sem.signal();
    };
    auto tcp = create_tcp_server(&handler, poll);
    server.listen(tcp);
    aio::Interrupt interrupt{server.interrupt, poll};
    aio::run(poll, close_after(interrupt, tcp), tcp.consumer, interrupt.consumer);

    REQUIRE(request_count == NUM_CLIENTS);
}

TEST_CASE("handles client disconnect", "[cql.tcp]") {
    TestServer server(free_port());

    threads::Semaphore done{0};

    threads::Thread client_thread = threads::launch("test-client", [&]() {
        server.listening.wait();
        {
            Socket client{socket_open()};
            CHECK(socket_connect(client, "127.0.0.1", server.port));
        }
        done.wait();
        server.stop();
    });

    Poll poll{};
    auto handler = [&](Request req) -> coroutine::Task<> {
        DynamicArray<U8> buf{};
        CHECK(co_await tcp::receive(req, buf) == Error::ConnectionClosed);

        done.signal();
    };
    auto tcp = create_tcp_server(&handler, poll);
    server.listen(tcp);
    aio::Interrupt interrupt{server.interrupt, poll};
    aio::run(poll, close_after(interrupt, tcp), tcp.consumer, interrupt.consumer);
}

TEST_CASE("tracks statistics correctly", "[cql.tcp]") {
    TestServer server(free_port());

    threads::Semaphore done{0};

    threads::Thread client_thread = threads::launch("test-client", [&]() {
        server.listening.wait();
        {
            Socket client{socket_open()};
            CHECK(socket_connect(client, "127.0.0.1", server.port));
            socket_send_all(client, "TESTDATA", 8);
        }
        done.wait();
        server.stop();
    });

    Poll poll{};
    auto handler = [&](Request req) -> coroutine::Task<> {
        DynamicArray<U8> buf{};
        CHECK(co_await tcp::receive(req, buf) == Error::None);

        done.signal();
    };
    auto tcp = create_tcp_server(&handler, poll);
    server.listen(tcp);
    aio::Interrupt interrupt{server.interrupt, poll};
    aio::run(poll, close_after(interrupt, tcp), tcp.consumer, interrupt.consumer);

    REQUIRE(tcp.stats->total_connections >= 1);
    REQUIRE(tcp.stats->total_bytes_read >= 8);
}

TEST_CASE("binary data with null bytes", "[cql.tcp]") {
    TestServer server(free_port());

    threads::Semaphore done{0};
    std::vector<U8>    received;

    threads::Thread client_thread = threads::launch("test-client", [&]() {
        server.listening.wait();
        {
            Socket client{socket_open()};
            CHECK(socket_connect(client, "127.0.0.1", server.port));
            char binary_data[10] = {0x01, 0x00, 0x02, 0x00, 0x03, 0x00, 0x04, 0x00, 0x05, 0x00};
            socket_send_all(client, binary_data, 10);
        }
        done.wait();
        server.stop();
    });

    Poll poll{};
    auto handler = [&](Request req) -> coroutine::Task<> {
        DynamicArray<U8> buf{};
        CHECK(co_await tcp::receive(req, buf) == Error::None);
        received.assign(buf.ptr, buf.ptr + buf.length);

        done.signal();
    };
    auto tcp = create_tcp_server(&handler, poll);
    server.listen(tcp);
    aio::Interrupt interrupt{server.interrupt, poll};
    aio::run(poll, close_after(interrupt, tcp), tcp.consumer, interrupt.consumer);

    REQUIRE(received.size() >= 10);
    REQUIRE(received[0] == 0x01);
    REQUIRE(received[1] == 0x00);
    REQUIRE(received[2] == 0x02);
    REQUIRE(received[4] == 0x03);
}

namespace {
    // receives exactly `length` bytes, giving up at the deadline instead of blocking forever
    bool receive_exactly_before(Handle socket, U8* out, U64 length, S64 deadline_us) {
        socket_set_option(socket, SocketOption::NonBlocking, true);
        U64 received = 0;
        while (received < length && monotonic_us() < deadline_us) {
            auto result = socket_receive(socket, out + received, U32(length - received));
            if (result.error == SocketError::None && result.byte_count > 0) {
                received += result.byte_count;
            } else if (result.error == SocketError::WouldBlock) {
                sleep_ms(1);
            } else {
                return false;
            }
        }
        return received == length;
    }

    // echoes back the first `length` bytes received
    auto make_echo_handler(U64 length) {
        return [length](Request req) -> coroutine::Task<> {
            DynamicArray<U8> buf{};
            while (buf.length < length) {
                if (co_await tcp::receive(req, buf) != Error::None) {
                    co_return;
                }
            }
            co_await tcp::send(req, buf.ptr, buf.length);
        };
    }
}

TEST_CASE("idle connections beyond the receive buffer count do not block others", "[cql.tcp]") {
    bool       try_uring = GENERATE(false, true);
    TestServer server(free_port());

    // well past the smallest ring allowed below, so idle receives would exhaust
    // every buffer if they held one while waiting
    constexpr int     IDLE_COUNT = 32;
    std::atomic<bool> echoed{false};

    threads::Thread client_thread = threads::launch("test-client", [&]() {
        server.listening.wait();
        Handle idle[IDLE_COUNT];
        for (auto& h : idle) {
            h = socket_open();
            socket_connect(h, "127.0.0.1", server.port);
        }
        {
            Socket client{socket_open()};
            if (socket_connect(client, "127.0.0.1", server.port)) {
                socket_send_all(client, "PING", 4);
                U8 reply[4]{};
                echoed = receive_exactly_before(client.handle, reply, 4, monotonic_us() + 5'000'000) && memcmp(reply, "PING", 4) == 0;
            }
        }
        // idle connections are still open: shutdown must tear down their pending receives
        server.stop();
        for (auto& h : idle) {
            socket_close(h);
        }
    });

    Poll poll{};
    auto handler = make_echo_handler(4);
    auto tcp     = create_tcp_server(&handler, poll, try_uring, uring::IOBudgetOverride{.buffer_size = {}, .buffer_count = 8, .queue_depth = {}});
    server.listen(tcp);
    aio::Interrupt interrupt{server.interrupt, poll};
    aio::run(poll, close_after(interrupt, tcp), tcp.consumer, interrupt.consumer);
    client_thread = {};

    if (try_uring && get_kernel_features()->io_uring.supported) {
        REQUIRE(type_matches_tag<UringListenerState>(tcp.state));
    }
    REQUIRE(echoed);
}

TEST_CASE("echoes a payload much larger than one receive or send", "[cql.tcp]") {
    bool          try_uring = GENERATE(false, true);
    TestServer    server(free_port());
    constexpr U64 DATA_SIZE = 4_mb;

    std::vector<U8> sent(DATA_SIZE);
    for (U64 i = 0; i < DATA_SIZE; i++) {
        sent[i] = U8((i * 131) ^ (i >> 7));
    }
    std::vector<U8>   received(DATA_SIZE);
    std::atomic<bool> complete{false};

    threads::Thread client_thread = threads::launch("test-client", [&]() {
        server.listening.wait();
        {
            Socket client{socket_open()};
            if (socket_connect(client, "127.0.0.1", server.port)) {
                socket_send_all(client, sent.data(), U32(sent.size()));
                complete = receive_exactly_before(client.handle, received.data(), DATA_SIZE, monotonic_us() + 10'000'000);
            }
        }
        server.stop();
    });

    Poll poll{};
    auto handler = make_echo_handler(DATA_SIZE);
    auto tcp     = create_tcp_server(&handler, poll, try_uring);
    server.listen(tcp);
    aio::Interrupt interrupt{server.interrupt, poll};
    aio::run(poll, close_after(interrupt, tcp), tcp.consumer, interrupt.consumer);
    client_thread = {};

    if (try_uring && get_kernel_features()->io_uring.supported) {
        REQUIRE(type_matches_tag<UringListenerState>(tcp.state));
    }
    REQUIRE(complete);
    REQUIRE(received == sent);
    REQUIRE(tcp.stats->total_bytes_read == DATA_SIZE);
    REQUIRE(tcp.stats->total_bytes_written == DATA_SIZE);
}

namespace {
    // Lets another thread resume the handlers parked here.
    struct Parking {
        Notifier             release;
        coroutine::WaitQueue parked;
        aio::EventConsumer   consumer;

        explicit Parking(Poll& poll) {
            poll_unblock_on(poll, release);
            consumer = aio::EventConsumer{
                .max_events = 1,
                .on_unblock = aio::OnUnblockFunctor{[this](const TArrayView<PollEvent>& events) {
                    if (aio::has_event_for(events, release.read)) {
                        drain_notifier(release);
                        coroutine::wake_all(parked);
                    }
                }}
            };
        }
        Parking(const Parking&)            = delete;
        Parking& operator=(const Parking&) = delete;
    };
}

// A connection with unread pipelined input while its handler is busy elsewhere
// (e.g. waiting on a commit) must not wake the event loop until something changes.
TEST_CASE("unread input on a busy connection does not spin the event loop", "[cql.tcp]") {
    bool       try_uring = GENERATE(false, true);
    TestServer server(free_port());

    Poll              poll{};
    Parking           parking{poll};
    std::atomic<bool> replied{false};

    threads::Thread client_thread = threads::launch("test-client", [&]() {
        server.listening.wait();
        {
            Socket client{socket_open()};
            if (socket_connect(client, "127.0.0.1", server.port)) {
                socket_send_all(client, "ONE", 3);
                sleep_ms(20);
                socket_send_all(client, "TWO", 3);
                sleep_ms(200);
                signal_notify_safe(parking.release);
                U8 reply[3]{};
                replied = receive_exactly_before(client.handle, reply, 3, monotonic_us() + 5'000'000) && memcmp(reply, "TWO", 3) == 0;
            }
        }
        server.stop();
    });

    // @note one read may return both requests, so they share one buffer
    auto handler = [&](Request req) -> coroutine::Task<> {
        DynamicArray<U8> received{};
        if (co_await tcp::receive(req, received) != Error::None) {
            co_return;
        }
        co_await coroutine::wait(parking.parked);
        while (received.length < 6) {
            if (co_await tcp::receive(req, received) != Error::None) {
                co_return;
            }
        }
        co_await tcp::send(req, received.ptr + 3, 3);
    };

    auto tcp = create_tcp_server(&handler, poll, try_uring);
    server.listen(tcp);
    aio::Interrupt interrupt{server.interrupt, poll};

    U64                wakeups = 0;
    aio::EventConsumer counter{
        .max_events = 0,
        .on_unblock = aio::OnUnblockFunctor{[&](const TArrayView<PollEvent>&) {
            wakeups++;
        }}
    };

    aio::run(poll, close_after(interrupt, tcp), tcp.consumer, interrupt.consumer, parking.consumer, counter);
    client_thread = {};

    REQUIRE(replied);
    // connect, two requests, release, reply, close and stop: a few dozen at most,
    // versus hundreds of thousands while the unread request sat in the socket
    CHECK(wakeups < 50);
}

TEST_CASE("a handler whose client is gone runs to its end", "[cql.tcp]") {
    bool       try_uring = GENERATE(false, true);
    TestServer server(free_port());
    Poll       poll{};
    Parking    parking{poll};

    threads::Semaphore busy{0};
    threads::Semaphore returned{0};

    threads::Thread client_thread = threads::launch("test-client", [&]() {
        server.listening.wait();
        {
            Socket client{socket_open()};
            CHECK(socket_connect(client, "127.0.0.1", server.port));
            socket_send_all(client, "ONE", 3);
            busy.wait();
        }
        // @note closing with a reply unread resets the connection, which reports an error at once
        sleep_ms(50);
        signal_notify_safe(parking.release);
        returned.wait();
        server.stop();
    });

    Error after   = Error::None;
    auto  handler = [&](Request req) -> coroutine::Task<> {
        DynamicArray<U8> received{};
        co_await tcp::receive(req, received);
        co_await tcp::send(req, received.ptr, received.length);
        busy.signal();
        co_await coroutine::wait(parking.parked);
        after = co_await tcp::receive(req, received);
        returned.signal();
    };
    auto tcp = create_tcp_server(&handler, poll, try_uring);
    server.listen(tcp);
    aio::Interrupt interrupt{server.interrupt, poll};
    aio::run(poll, close_after(interrupt, tcp), tcp.consumer, interrupt.consumer, parking.consumer);
    CHECK(after != Error::None);
}

TEST_CASE("a server stops once every handler has returned", "[cql.tcp]") {
    bool       try_uring = GENERATE(false, true);
    TestServer server(free_port());
    Poll       poll{};
    Parking    parking{poll};

    constexpr U64      UNREAD_BYTES = 64_mb;
    threads::Semaphore started{0};

    threads::Thread client_thread = threads::launch("test-client", [&]() {
        server.listening.wait();
        Socket clients[3];
        for (U64 i = 0; i < 3; i++) {
            clients[i] = Socket{socket_open()};
            CHECK(socket_connect(clients[i], "127.0.0.1", server.port));
            socket_send_all(clients[i], &"RSP"[i], 1);
            started.wait();
        }
        sleep_ms(50);
        server.stop();
        sleep_ms(50);
        signal_notify_safe(parking.release);
        U8 byte = 0;
        CHECK(socket_receive(clients[0], &byte, 1).byte_count == 0);
    });

    U64  returned = 0;
    auto handler  = [&](Request req) -> coroutine::Task<> {
        DynamicArray<U8> received{};
        co_await tcp::receive(req, received);
        started.signal();
        switch (received[0]) {
            case 'R': // waits to receive
                CHECK(co_await tcp::receive(req, received) != Error::None);
                break;
            case 'S': { // waits to send to a client that does not read
                DynamicArray<U8> unread;
                resize(unread, UNREAD_BYTES);
                CHECK(co_await tcp::send(req, unread.ptr, unread.length) != Error::None);
                break;
            }
            case 'P': // busy elsewhere
                co_await coroutine::wait(parking.parked);
                CHECK(co_await tcp::send(req, received.ptr, 1) == Error::ConnectionClosed);
                break;
        }
        returned++;
    };
    auto tcp = create_tcp_server(&handler, poll, try_uring);
    server.listen(tcp);
    aio::Interrupt interrupt{server.interrupt, poll};
    aio::run(poll, close_after(interrupt, tcp), tcp.consumer, interrupt.consumer, parking.consumer);
    CHECK(returned == 3);
    CHECK(tcp.stats->active_connections == 0);
}
