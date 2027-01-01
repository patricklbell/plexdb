module;
#include <coroutine>

export module plexdb.test.io_backends;

import plexdb.base;
import plexdb.aio;
import plexdb.coroutine;
import plexdb.os;
import plexdb.test.sim_io;

using namespace plexdb;

export {
    enum class IoBackend : U8 {
        Sync,
        Aio,
        Uring,
        Sim,
    };
    inline constexpr IoBackend IO_BACKENDS[] = {IoBackend::Sync, IoBackend::Aio, IoBackend::Uring, IoBackend::Sim};

    // small, so that a few operations use them up
    inline constexpr U64 BACKEND_BUFFER_BYTES = 4096;
    inline constexpr U32 BACKEND_QUEUE_DEPTH  = 8;

    struct IoRunner {
        aio::FileIOContext ctx;
        aio::EventConsumer consumer{};
        os::Poll*          poll = nullptr;
        SimStorage*        sim  = nullptr; // of IoBackend::Sim, which has latency
    };

    const char* name_of(IoBackend backend);

    // false, without calling `body`, where the system lacks the backend
    bool with_backend(IoBackend backend, AutoFunctor<void(IoRunner&)> body);

    template<typename T>
    T run_io(IoRunner & runner, coroutine::Task<T> task) {
        if (runner.sim) {
            return sim_run(runner.sim->io, move(task));
        }
        return aio::run(*runner.poll, move(task), runner.consumer);
    }
}
