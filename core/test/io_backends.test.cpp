module;
#include <coroutine>

module plexdb.test.io_backends;

import plexdb.base;
import plexdb.aio;
import plexdb.arena;
import plexdb.coroutine;
import plexdb.os;
import plexdb.os.uring;
import plexdb.threads;
import plexdb.test.sim_io;

using namespace plexdb;

const char* name_of(IoBackend backend) {
    switch (backend) {
        case IoBackend::Sync:
            return "sync";
        case IoBackend::Aio:
            return "Linux AIO";
        case IoBackend::Uring:
            return "io_uring";
        case IoBackend::Sim:
            return "simulated";
    }
    return "";
}

bool with_backend(IoBackend backend, AutoFunctor<void(IoRunner&)> body) {
    threads::Scope scratch = threads::scratch();
    os::Poll       poll{};
    switch (backend) {
        case IoBackend::Sync: {
            IoRunner runner{.ctx = aio::create_sync_file_io_context(), .poll = &poll};
            body(runner);
            return true;
        }
        case IoBackend::Aio: {
            os::AIOContext aio_ctx{BACKEND_QUEUE_DEPTH, os::aio_notifier_create()};
            if (!aio_ctx) {
                return false;
            }
            auto [ctx, consumer] = aio::create_aio_async_file_io_context(&aio_ctx, *scratch.arena, poll);
            IoRunner runner{.ctx = move(ctx), .consumer = move(consumer), .poll = &poll};
            body(runner);
            return true;
        }
        case IoBackend::Uring: {
            if (!uring::get_ring_settings().available) {
                return false;
            }
            uring::Ring ring{os::zero_handle(), BACKEND_QUEUE_DEPTH, BACKEND_BUFFER_BYTES, BACKEND_QUEUE_DEPTH};
            if (!ring || os::is_zero_handle(ring.event_fd)) {
                return false;
            }
            auto [ctx, consumer] = aio::create_uring_async_file_io_context(&ring, *scratch.arena, poll);
            IoRunner runner{.ctx = move(ctx), .consumer = move(consumer), .poll = &poll};
            body(runner);
            return true;
        }
        case IoBackend::Sim: {
            SimStorage storage;
            storage.io.latency = {
                .access = {.start = 1,  .end = 50},
                .sync   = {.start = 1, .end = 500}
            };
            IoRunner runner{.ctx = sim_io_context(&storage.io), .poll = &poll, .sim = &storage};
            body(runner);
            return true;
        }
    }
    return false;
}
