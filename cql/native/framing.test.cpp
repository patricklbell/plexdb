#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_adapters.hpp>
#include <catch2/generators/catch_generators_random.hpp>

#include <coroutine>
#include <random>

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.tcp;

import cql.native.connection;
import cql.native.framing;
import cql.native.request_slots;

using namespace plexdb;
using namespace cql::native;

namespace {
    constexpr U64 HEADER_BYTE_COUNT = 9;

    // a client that takes one send at a time, each only once `accept` is set
    struct SlowClient {
        bool                           accept = true;
        tcp::Error                     result = tcp::Error::None;
        coroutine::WaitQueue           accepted;
        DynamicArray<DynamicArray<U8>> sends;
        U64                            sending = 0;
        tcp::ReceiveFunctor            receive;
        tcp::SendFunctor               send{[this](tcp::Connection*, const U8* data, U64 byte_count) {
            return take(data, byte_count);
        }};
        tcp::Request                   request{.connection = nullptr, .receive = &receive, .send = &send};

        coroutine::Task<tcp::Error> take(const U8* data, U64 byte_count) {
            sending++;
            CHECK(sending == 1);
            DynamicArray<U8> bytes;
            for (U64 i = 0; i < byte_count; i++) {
                push_back(bytes, data[i]);
            }
            push_back(sends, move(bytes));
            co_await coroutine::wait(accepted, [this] { return accept; });
            sending--;
            co_return result;
        }
    };

    coroutine::Task<> respond(Connection& c, S16 stream, U64 body_byte_count) {
        Frame frame{.body = {}, .conn = &c, .op = 8, .stream = stream};
        for (U64 i = 0; i < body_byte_count; i++) {
            push_back(frame.body, U8(stream));
        }
        co_await send_frame(frame);
    }

    // the streams of the envelopes in `bytes`, which must all be whole
    DynamicArray<S16> streams_in(const DynamicArray<U8>& bytes) {
        DynamicArray<S16> streams;
        U64               at = 0;
        while (at < bytes.length) {
            REQUIRE(bytes.length - at >= HEADER_BYTE_COUNT);
            U64 size = envelope_size(bytes.ptr + at);
            REQUIRE(size <= bytes.length - at);
            S16 stream = S16(U16(bytes[at + 2] << 8) | U16(bytes[at + 3]));
            for (U64 i = HEADER_BYTE_COUNT; i < size; i++) {
                REQUIRE(bytes[at + i] == U8(stream));
            }
            push_back(streams, stream);
            at += size;
        }
        return streams;
    }
}

TEST_CASE("responses that are ready together share a send", "[cql.native][framing]") {
    SlowClient client;
    Connection c;
    c.req         = &client.request;
    client.accept = false;

    auto test = [&]() -> coroutine::Task<> {
        coroutine::JobSet jobs;
        for (S16 i = 0; i < 10; i++) {
            coroutine::start(jobs, respond(c, i, U64(i) * 100));
        }
        while (client.sends.length == 0) {
            co_await coroutine::yield();
        }
        // these wait for the first send to finish
        for (S16 i = 10; i < 30; i++) {
            coroutine::start(jobs, respond(c, i, 5));
        }
        co_await coroutine::yield();
        co_await coroutine::yield();
        CHECK(client.sends.length == 1);
        client.accept = true;
        coroutine::wake_all(client.accepted);
        co_await coroutine::join(jobs);
        co_await finish_sending(c);
    };
    coroutine::run(test(), [] { return false; });

    REQUIRE(client.sends.length == 2);
    DynamicArray<S16> first  = streams_in(client.sends[0]);
    DynamicArray<S16> second = streams_in(client.sends[1]);
    REQUIRE(first.length == 10);
    REQUIRE(second.length == 20);
    for (U64 i = 0; i < 30; i++) {
        CHECK(U64(i < 10 ? first[i] : second[i - 10]) == i);
    }
    CHECK(c.unsent.length == 0);
}

TEST_CASE("responses wait for the client only while too much is unsent", "[cql.native][framing]") {
    SlowClient   client;
    RequestSlots slots;
    Connection   c;
    c.req         = &client.request;
    c.slots       = &slots;
    client.accept = false;

    U64  returned = 0;
    auto counted  = [&](S16 stream) -> coroutine::Task<> {
        co_await respond(c, stream, 400'000);
        returned++;
    };
    auto test = [&]() -> coroutine::Task<> {
        coroutine::JobSet jobs;
        coroutine::start(jobs, counted(0));
        while (client.sends.length == 0) {
            co_await coroutine::yield();
        }
        CHECK(returned == 1);
        for (S16 i = 1; i < 10; i++) {
            coroutine::start(jobs, counted(i));
        }
        for (int i = 0; i < 20; i++) {
            co_await coroutine::yield();
        }
        CHECK(client.sends.length == 1);
        // 1 MiB may wait for the client
        CHECK(returned == 4);
        CHECK(slots.stalled == 6);
        client.accept = true;
        coroutine::wake_all(client.accepted);
        co_await coroutine::join(jobs);
        co_await finish_sending(c);
        CHECK(slots.stalled == 0);
    };
    coroutine::run(test(), [] { return false; });

    U64 next = 0;
    for (const auto& send : client.sends) {
        for (S16 stream : streams_in(send)) {
            CHECK(U64(stream) == next++);
        }
    }
    CHECK(next == 10);
}

TEST_CASE("every response returns after a failed send and nothing more is sent", "[cql.native][framing]") {
    SlowClient client;
    Connection c;
    c.req         = &client.request;
    client.accept = false;
    client.result = tcp::Error::ConnectionClosed;

    auto test = [&]() -> coroutine::Task<> {
        coroutine::JobSet jobs;
        coroutine::start(jobs, respond(c, 1, 10));
        while (client.sends.length == 0) {
            co_await coroutine::yield();
        }
        for (S16 i = 2; i < 10; i++) {
            coroutine::start(jobs, respond(c, i, 10));
        }
        co_await coroutine::yield();
        client.accept = true;
        coroutine::wake_all(client.accepted);
        co_await coroutine::join(jobs);
        co_await finish_sending(c);
        co_await respond(c, 10, 10);
    };
    coroutine::run(test(), [] { return false; });

    CHECK(c.write_failed);
    CHECK(client.sends.length == 1);
    CHECK(c.unsent.length == 0);
}

TEST_CASE("bytes received in random pieces are read back in order", "[cql.native][framing][random]") {
    U32 seed = GENERATE(take(10, random(0_u32, MAX_U32)));
    CAPTURE(seed);
    std::mt19937 rng(seed);

    constexpr U64 TOTAL = 100'000;
    U64           sent  = 0;
    auto          value = [](U64 at) {
        return U8(at * 31 + at / 251);
    };

    tcp::ReceiveFunctor receive{[&](tcp::Connection*, DynamicArray<U8>* out) -> coroutine::Task<tcp::Error> {
        if (sent == TOTAL) {
            co_return tcp::Error::ConnectionClosed;
        }
        for (U64 left = min(U64(1 + rng() % 3000), TOTAL - sent); left > 0; left--) {
            push_back(*out, value(sent++));
        }
        co_return tcp::Error::None;
    }};
    tcp::SendFunctor    send;
    tcp::Request        request{.connection = nullptr, .receive = &receive, .send = &send};
    Connection          c;
    c.req = &request;

    auto test = [&]() -> coroutine::Task<> {
        ReceiveBuffer buf;
        U64           read = 0;
        while (true) {
            U64 wanted = 1 + rng() % 2000;
            if (!co_await fill_to(c, buf, wanted)) {
                break;
            }
            TArrayView<const U8> bytes = unread(buf);
            REQUIRE(bytes.length >= wanted);
            bool same = true;
            for (U64 i = 0; i < bytes.length; i++) {
                same &= bytes[i] == value(read + i);
            }
            REQUIRE(same);
            consume(buf, wanted);
            read += wanted;
        }
        CHECK(read + unread(buf).length == TOTAL);
    };
    coroutine::run(test(), [] { return false; });
}
