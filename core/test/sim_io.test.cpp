module;
#include <coroutine>

module plexdb.test.sim_io;

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.test.random;
import plexdb.test.sim_disk;

using namespace plexdb;

os::FileResult complete_result(const SimOp& op) {
    switch (op.kind) {
        case SimOpKind::Read:
        case SimOpKind::Write:
            return os::FileResult{.byte_count = op.range.end - op.range.start};
        case SimOpKind::Sync:
        case SimOpKind::Resize:
        case SimOpKind::Delay:
            return os::FileResult{};
    }
    return os::FileResult{};
}

static const char* name_of(SimOpKind kind) {
    switch (kind) {
        case SimOpKind::Read:
            return "file read";
        case SimOpKind::Write:
            return "file write";
        case SimOpKind::Sync:
            return "file sync";
        case SimOpKind::Resize:
            return "file resize";
        case SimOpKind::Delay:
            return "delay";
    }
    return "";
}

static void check(const SimOp& op, os::FileResult result) {
    os::check_io(name_of(op.kind), result, complete_result(op).byte_count);
}

static bool is_access(SimOpKind kind) {
    return kind == SimOpKind::Read || kind == SimOpKind::Write;
}

static void record(SimIo& io, U64 op, bool completes) {
    push_back(io.history.events, SimEvent{.op = op, .completes = completes, .at_us = io.now_us});
}

// marks reads racing with `op`; returns whether `op` is one
static bool races(SimIo& io, const SimOp& op) {
    bool raced = false;
    for (SimParked& p : io.parked) {
        SimOpKind other = io.history.ops[p.op].kind;
        if (!is_access(op.kind) || !is_access(other) || !overlaps(op, io.history.ops[p.op])) {
            continue;
        }
        assert_true_always(op.kind == SimOpKind::Read || other == SimOpKind::Read, "two writes in flight touch the same bytes");
        p.raced |= op.kind == SimOpKind::Write;
        raced |= other == SimOpKind::Write;
    }
    return raced;
}

static U64 begin(SimIo& io, SimOp op) {
    if (io.forgets && io.parked.length == 0) {
        clear(io.history.ops);
        clear(io.history.events);
    }
    op.id = io.disk->op_count;
    U64 n = io.history.ops.length;
    push_back(io.history.ops, move(op));
    record(io, n, false);
    issue(*io.disk, io.history.ops[n]);
    return n;
}

static os::FileResult end(SimIo& io, const SimParked& p) {
    const SimOp&   op     = io.history.ops[p.op];
    os::FileResult result = io.results ? io.results(op) : complete_result(op);
    if (result != complete_result(op)) {
        return result;
    }
    record(io, p.op, true);
    complete(*io.disk, op);
    U64 length = op.range.end - op.range.start;
    if (op.kind == SimOpKind::Read && p.out && length > 0) {
        os::memory_copy(p.out, io.disk->files[op.file].current.ptr + op.range.start, length);
        if (p.raced) {
            os::memory_set(p.out, 0xA5, length);
        }
    }
    if (op.kind == SimOpKind::Write && p.in && length > 0) {
        assert_true_always(os::memory_compare(p.in, op.bytes.ptr, length) == 0, "a buffer changed while its write was in flight");
    }
    return result;
}

static bool has_latency(const SimIo& io) {
    return io.latency.access.end > 0 || io.latency.sync.end > 0;
}

static U64 duration(SimIo& io, const SimOp& op) {
    if (op.kind == SimOpKind::Delay) {
        return op.range.end;
    }
    return between(io.rng, op.kind == SimOpKind::Sync ? io.latency.sync : io.latency.access);
}

static SimParked* find_parked(SimIo& io, U64 op) {
    for (SimParked& p : io.parked) {
        if (p.op == op) {
            return &p;
        }
    }
    return nullptr;
}

static SimOp delay_op(U64 microseconds) {
    return SimOp{
        .kind = SimOpKind::Delay, .range = {.start = 0, .end = microseconds},
             .bytes = {}
    };
}

// returns the operation, in flight if `done` is still to be woken
static U64 start_op(SimIo& io, SimOp op, void* out, const void* in, coroutine::WaitQueue* done) {
    SimParked parked{.op = begin(io, move(op)), .held = false, .due_us = 0, .out = out, .in = in, .raced = false, .done = done};
    parked.raced  = races(io, io.history.ops[parked.op]);
    parked.held   = io.holds && io.holds(io.history.ops[parked.op]);
    parked.due_us = io.now_us + S64(duration(io, io.history.ops[parked.op]));
    if (!parked.held && !has_latency(io)) {
        io.now_us = parked.due_us;
        check(io.history.ops[parked.op], end(io, parked));
        coroutine::wake_all(*done);
    } else {
        push_back(io.parked, parked);
    }
    return parked.op;
}

static coroutine::Task<> run_op(SimIo* io, SimOp op, void* out, const void* in) {
    coroutine::WaitQueue done;
    U64                  started = start_op(*io, move(op), out, in, &done);
    if (find_parked(*io, started)) {
        co_await coroutine::wait(done);
    }
}

static U64 size_of(const SimIo& io, os::Handle file) {
    assert_true_always(file_of(file) < io.disk->files.length, "no such simulated file");
    return io.disk->files[file_of(file)].current.length;
}

static constexpr S64 BOOTED_UNIX_US = 1'700'000'000'000'000;

SimShims::SimShims(SimIo* io)
    : shims(
          [io]() { return io->now_us * 1000; },
          [io]() { return (BOOTED_UNIX_US + io->now_us) * 1000; },
          [io](U32 ms) { io->now_us += S64(ms) * 1000; },
          [io](U8* out, U64 count) {
              for (U64 i = 0; i < count; i++) {
                  out[i] = U8(next(io->entropy));
              }
          },
          [io](os::Handle f, U64 byte_count) {
              size_of(*io, f);
              SimOp op{
                  .kind = SimOpKind::Resize, .file = file_of(f), .range = {.start = 0, .end = byte_count},
                          .bytes = {}
              };
              return end(*io, SimParked{.op = begin(*io, move(op))});
          },
          [io](os::Handle f) { return size_of(*io, f); }
      ) {
}

aio::FileIOContext sim_io_context(SimIo* io) {
    return aio::FileIOContext{
        aio::FileReadFunctor{[io](os::Handle f, Rng1U64 rng, void* out) -> coroutine::Task<> {
            assert_true_always(rng.end <= size_of(*io, f), "read past the end of a simulated file");
            co_await run_op(io, SimOp{.kind = SimOpKind::Read, .file = file_of(f), .range = rng, .bytes = {}}, out, nullptr);
        }},
        aio::FileWriteFunctor{[io](os::Handle f, Rng1U64 rng, const void* in) -> coroutine::Task<> {
            size_of(*io, f);
            SimOp op{.kind = SimOpKind::Write, .file = file_of(f), .range = rng, .bytes = {}};
            resize(op.bytes, rng.end - rng.start);
            os::memory_copy(op.bytes.ptr, in, op.bytes.length);
            co_await run_op(io, move(op), nullptr, in);
        }},
        aio::FileSyncFunctor{[io](os::Handle f) -> coroutine::Task<> {
            size_of(*io, f);
            co_await run_op(io, SimOp{.kind = SimOpKind::Sync, .file = file_of(f), .range = {}, .bytes = {}}, nullptr, nullptr);
        }},
        aio::WakeAfterFunctor{[io](coroutine::WaitQueue* queue, U64 microseconds) {
            // @note the kernel completes a replaced one too
            if (SimParked* replaced = find_parked(*io, io->wake_op)) {
                replaced->done = nullptr;
            }
            io->wake_op = queue ? start_op(*io, delay_op(microseconds), nullptr, nullptr, queue) : MAX_U64;
        }},
    };
}

coroutine::Task<> sim_delay(SimIo* io, U64 microseconds) {
    co_await run_op(io, delay_op(microseconds), nullptr, nullptr);
}

// ============================================================================
// completions
// ============================================================================
void sim_finish(SimIo& io, U64 nth) {
    assert_true_always(nth < io.parked.length, "no such operation in flight");
    SimParked p = io.parked[nth];
    for (U64 i = nth; i + 1 < io.parked.length; i++) {
        io.parked[i] = io.parked[i + 1];
    }
    pop_back(io.parked);
    // a delay never ends early
    if (io.history.ops[p.op].kind == SimOpKind::Delay) {
        io.now_us = max(io.now_us, p.due_us);
    }
    check(io.history.ops[p.op], end(io, p));
    if (p.done) {
        coroutine::wake_all(*p.done);
    }
}

bool sim_step(SimIo& io) {
    U64 next = MAX_U64;
    for (U64 i = 0; i < io.parked.length; i++) {
        bool sooner = next == MAX_U64 || io.parked[i].due_us < io.parked[next].due_us;
        if (!io.parked[i].held && sooner) {
            next = i;
        }
    }
    if (next == MAX_U64) {
        return false;
    }
    io.now_us = max(io.now_us, io.parked[next].due_us);
    sim_finish(io, next);
    return true;
}

void sim_release(SimIo& io) {
    io.holds = {};
    while (io.parked.length > 0) {
        sim_finish(io);
    }
}

// ============================================================================
// history
// ============================================================================
SimOpFilter sim_ops(SimOpKind kind) {
    return [kind](const SimOp& op) {
        return op.kind == kind;
    };
}

SimOpFilter sim_ops(SimOpKind kind, os::Handle file) {
    return [kind, file](const SimOp& op) {
        return op.kind == kind && op.file == file_of(file);
    };
}

U64 count_issued(const SimIo& io, const SimOpFilter& matches) {
    U64 count = 0;
    for (const SimOp& op : io.history.ops) {
        count += U64(matches(op));
    }
    return count;
}

U64 count_in_flight(const SimIo& io, const SimOpFilter& matches) {
    U64 count = 0;
    for (const SimParked& p : io.parked) {
        count += U64(matches(io.history.ops[p.op]));
    }
    return count;
}

void replay(SimDisk& disk, const SimHistory& history, const SimEvent& event) {
    const SimOp& op = history.ops[event.op];
    if (event.completes) {
        complete(disk, op);
    } else {
        issue(disk, op);
    }
}

AutoString8 trace(const SimDisk& disk, const SimHistory& history, U64 at, U64 lines) {
    constexpr U64 AFTER = 4;
    AutoString8   out;
    U64           first = max(at, lines) - lines;
    U64           last  = min(at + AFTER, history.events.length);
    if (first > 0) {
        out += fmt("    ... %llu earlier events\n", first);
    }
    for (U64 i = first; i <= last; i++) {
        if (i == at) {
            out += String8(">>> here\n");
        }
        if (i < history.events.length) {
            const SimEvent& event = history.events[i];
            AutoString8     op    = describe(disk, history.ops[event.op]);
            out += fmt("%7llu %8lld us  %s  %s\n", i, event.at_us, event.completes ? "done " : "start", op.c_str);
        }
    }
    return out;
}
