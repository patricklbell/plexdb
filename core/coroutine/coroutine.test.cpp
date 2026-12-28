#include <catch2/catch_test_macros.hpp>
#include <coroutine>
#include <map>
#include <optional>
#include <string_view>
#include <stdexcept>
#include <vector>

#include <plexdb/support/tracy/tracy.hpp>

import plexdb.base;
import plexdb.coroutine;
import plexdb.coroutine.fiber;
import plexdb.debug;
import plexdb.threads;

using namespace plexdb;
using namespace plexdb::coroutine;

namespace {
    // Lets every coroutine woken so far run, and whatever they wake in turn.
    Task<> settle() {
        while (has_ready()) {
            co_await yield();
        }
    }

    auto park(Waker& slot) {
        return Awaitable{
            [&slot](Waker w) { slot = w; },
            []() {
            }
        };
    }

    Task<> throw_boom() {
        throw std::runtime_error("boom");
        co_return;
    }
}

// ============================================================================
// Task
// ============================================================================

TEST_CASE("Task<int> returns value", "[coroutine]") {
    REQUIRE(run([]() -> Task<int> {
                co_return 42;
            }())
            == 42);
}

TEST_CASE("Task<void> runs only once awaited", "[coroutine]") {
    bool executed = false;
    auto task_fn  = [&]() -> Task<> {
        executed = true;
        co_return;
    };
    auto task = task_fn();
    REQUIRE_FALSE(executed);
    run(move(task));
    REQUIRE(executed);
}

TEST_CASE("Task chaining with co_await", "[coroutine]") {
    auto inner = []() -> Task<int> {
        co_return 10;
    };
    auto outer_fn = [&]() -> Task<int> {
        auto a = co_await inner();
        auto b = co_await inner();
        co_return a + b;
    };
    REQUIRE(run(outer_fn()) == 20);
}

TEST_CASE("Task deep chain with symmetric transfer", "[coroutine]") {
    auto leaf = []() -> Task<int> {
        co_return 1;
    };
    auto mid = [&]() -> Task<int> {
        auto v = co_await leaf();
        co_return v + 1;
    };
    auto root = [&]() -> Task<int> {
        auto v = co_await mid();
        co_return v + 1;
    };
    REQUIRE(run(root()) == 3);
}

TEST_CASE("Task move semantics", "[coroutine]") {
    auto make = []() -> Task<int> {
        co_return 7;
    };
    auto t1 = make();
    auto t2 = move(t1);
    REQUIRE(run(move(t2)) == 7);
}

TEST_CASE("a ValueTask holds a value or waits for a task", "[coroutine]") {
    Waker waker;
    auto  source = [&](bool wait) -> ValueTask<int> {
        if (!wait) {
            return 20;
        }
        return [](Waker& slot) -> Task<int> {
            co_await park(slot);
            co_return 20;
        }(waker);
    };
    auto twice = [](int x) {
        return x * 2 + 0.5;
    };

    ValueTask<double> ready = then(source(false), twice);
    CHECK(ready.await_ready());
    CHECK(run([&]() -> Task<double> {
              co_return co_await ready;
          }())
          == 40.5);

    double result = 0;
    auto   waits  = [&]() -> Task<> {
        result = co_await then(source(true), twice);
    };
    run([&]() -> Task<> {
        Job job;
        start(job, waits());
        co_await settle();
        CHECK(result == 0);
        wake(waker);
        co_await join(job);
    }());
    CHECK(result == 40.5);
}

TEST_CASE("a ValueTask rethrows its task's exception", "[coroutine]") {
    ValueTask<int> task = []() -> Task<int> {
        co_await throw_boom();
        co_return 1;
    }();
    auto mapped = then(move(task), [](int x) { return x + 1; });
    CHECK_THROWS_AS(run([&]() -> Task<int> {
                        co_return co_await mapped;
                    }()),
                    std::runtime_error);
}

TEST_CASE("Task<void> chaining", "[coroutine]") {
    int  counter = 0;
    auto step    = [&]() -> Task<> {
        counter++;
        co_return;
    };
    auto pipeline_fn = [&]() -> Task<> {
        co_await step();
        co_await step();
        co_await step();
    };
    run(pipeline_fn());
    REQUIRE(counter == 3);
}

TEST_CASE("run rethrows the root task's exception", "[coroutine]") {
    REQUIRE_THROWS_AS(run(throw_boom()), std::runtime_error);
}

// ============================================================================
// Scheduler
// ============================================================================

TEST_CASE("a woken coroutine runs after its waker, not inside it", "[coroutine][scheduler]") {
    Waker            parked;
    std::vector<int> order;
    auto             waiting_fn = [&]() -> Task<> {
        co_await park(parked);
        order.push_back(2);
    };
    auto body = [&]() -> Task<> {
        Job waiting;
        start(waiting, waiting_fn());
        co_await settle();
        REQUIRE(parked);

        wake(parked);
        REQUIRE_FALSE(parked);
        order.push_back(1);
        co_await join(waiting);
        order.push_back(3);
    };
    run(body());
    REQUIRE(order == std::vector<int>{1, 2, 3});
}

TEST_CASE("a woken coroutine may free the job that woke it", "[coroutine][scheduler]") {
    auto body = []() -> Task<> {
        WaitQueue          idle;
        bool               work_done  = false;
        bool               after_wake = false;
        std::optional<Job> worker{std::in_place};
        auto               worker_fn = [&]() -> Task<> {
            work_done = true;
            wake_all(idle);
            // still inside its own body after waking the owner
            after_wake = true;
            co_return;
        };
        start(*worker, worker_fn());
        while (!work_done) {
            co_await wait(idle);
        }
        REQUIRE(after_wake);
        co_await join(*worker);
        worker.reset();
    };
    run(body());
}

TEST_CASE("a wake outside run() is picked up by the next run()", "[coroutine][scheduler]") {
    Job   job;
    Waker parked;
    bool  resumed = false;
    auto  job_fn  = [&]() -> Task<> {
        co_await park(parked);
        resumed = true;
    };
    auto start_fn = [&]() -> Task<> {
        start(job, job_fn());
        co_await settle();
    };
    run(start_fn());
    REQUIRE(parked);

    wake(parked);
    REQUIRE_FALSE(resumed);
    run(join(job));
    REQUIRE(resumed);
}

TEST_CASE("yield lets other ready coroutines run first", "[coroutine][scheduler]") {
    std::vector<int> order;
    auto             other_fn = [&]() -> Task<> {
        order.push_back(1);
        co_return;
    };
    auto body = [&]() -> Task<> {
        Job other;
        start(other, other_fn());
        order.push_back(0);
        co_await yield();
        order.push_back(2);
        co_await join(other);
    };
    run(body());
    REQUIRE(order == std::vector<int>{0, 1, 2});
}

// ============================================================================
// Awaitable
// ============================================================================

TEST_CASE("Awaitable suspends and resumes with result", "[coroutine]") {
    Waker stored;
    int   result = 0;

    auto task_fn = [&]() -> Task<int> {
        int v = co_await Awaitable{
            [&](Waker w) { stored = w; },
            [&]() -> int {
                return result;
            }
        };
        co_return v * 2;
    };
    auto body = [&]() -> Task<> {
        Job  job;
        int  out     = 0;
        auto wrapper = [&]() -> Task<> {
            out = co_await task_fn();
        };
        start(job, wrapper());
        co_await settle();
        REQUIRE(stored);
        REQUIRE(running(job));

        result = 21;
        wake(stored); // simulates the event loop processing a completion
        co_await join(job);
        REQUIRE(out == 42);
    };
    run(body());
}

TEST_CASE("Awaitable forgets its waker only if destroyed before being woken", "[coroutine]") {
    Waker stored;
    int   deletes = 0;
    auto  task_fn = [&]() -> Task<> {
        co_await Awaitable{
            [&](Waker w) { stored = w; },
            []() {},
            [d = &deletes]() {
                (*d)++;
            }
        };
    };
    auto body = [&]() -> Task<> {
        Job job;
        start(job, task_fn());
        co_await settle();
        cancel(job);
        REQUIRE(deletes == 1);

        start(job, task_fn());
        co_await settle();
        wake(stored);
        cancel(job);
        REQUIRE(deletes == 1);
    };
    run(body());
}

// ============================================================================
// WaitQueue / Event
// ============================================================================

TEST_CASE("WaitQueue wakes in FIFO order, one or all", "[coroutine][sync]") {
    WaitQueue        q;
    std::vector<int> order;
    auto             waiter = [&](int id) -> Task<> {
        co_await wait(q);
        order.push_back(id);
    };
    auto body = [&]() -> Task<> {
        JobSet set;
        for (int i = 0; i < 3; i++) {
            spawn(set, waiter(i));
        }
        co_await settle();
        REQUIRE(waiter_count(q) == 3);

        wake_one(q);
        co_await settle();
        REQUIRE(order == std::vector<int>{0});

        wake_all(q);
        co_await join_all(set);
        REQUIRE(order == std::vector<int>{0, 1, 2});
        REQUIRE(empty(q));
    };
    run(body());
}

TEST_CASE("destroying a waiting coroutine takes it off the queue", "[coroutine][sync]") {
    WaitQueue q;
    auto      waiter = [&]() -> Task<> {
        co_await wait(q);
    };
    auto body = [&]() -> Task<> {
        JobSet set;
        spawn(set, waiter());
        spawn(set, waiter());
        co_await settle();
        REQUIRE(waiter_count(q) == 2);
        cancel_all(set);
        REQUIRE(empty(q));
    };
    run(body());
}

TEST_CASE("a waiter destroyed after wake_one passes the wake on", "[coroutine][sync]") {
    WaitQueue        q;
    std::vector<int> order;
    auto             waiter = [&](int id) -> Task<> {
        co_await wait(q);
        order.push_back(id);
    };
    auto body = [&]() -> Task<> {
        Job first;
        Job second;
        start(first, waiter(0));
        start(second, waiter(1));
        co_await settle();

        wake_one(q);
        cancel(first);
        co_await join(second);
        REQUIRE(order == std::vector<int>{1});
    };
    run(body());
}

TEST_CASE("Event wakes every waiter, and later waits return at once", "[coroutine][sync]") {
    Event e;
    int   woken  = 0;
    auto  waiter = [&]() -> Task<> {
        co_await wait(e);
        woken++;
    };
    auto body = [&]() -> Task<> {
        JobSet waiters;
        spawn(waiters, waiter());
        spawn(waiters, waiter());
        co_await settle();
        REQUIRE(woken == 0);

        set(e);
        co_await join_all(waiters);
        REQUIRE(woken == 2);
        co_await wait(e);
    };
    run(body());
}

// ============================================================================
// Mutex
// ============================================================================

TEST_CASE("Mutex hands the lock to waiters in order", "[coroutine][sync]") {
    Mutex            m;
    std::vector<int> order;
    auto             locker = [&](int id) -> Task<> {
        co_await lock(m);
        order.push_back(id);
        unlock(m);
    };
    auto body = [&]() -> Task<> {
        co_await lock(m);
        JobSet set;
        spawn(set, locker(1));
        spawn(set, locker(2));
        co_await settle();
        REQUIRE(waiter_count(m.waiters) == 2);

        unlock(m);
        // handed straight to the first waiter: nobody arriving meanwhile can take it
        REQUIRE(m.held);
        REQUIRE_FALSE(try_lock(m));

        co_await join_all(set);
        REQUIRE(order == std::vector<int>{1, 2});
        REQUIRE_FALSE(m.held);
    };
    run(body());
}

TEST_CASE("LockGuard releases the lock when its coroutine is destroyed", "[coroutine][sync]") {
    Mutex m;
    Waker parked;
    auto  holder = [&]() -> Task<> {
        co_await lock(m);
        LockGuard guard{&m};
        co_await park(parked);
    };
    auto body = [&]() -> Task<> {
        Job job;
        start(job, holder());
        co_await settle();
        REQUIRE(m.held);
        cancel(job);
        REQUIRE_FALSE(m.held);
    };
    run(body());
}

TEST_CASE("a lock waiter destroyed after the handoff passes the lock on", "[coroutine][sync]") {
    Mutex            m;
    std::vector<int> order;
    auto             locker = [&](int id) -> Task<> {
        co_await lock(m);
        order.push_back(id);
        unlock(m);
    };
    auto body = [&]() -> Task<> {
        co_await lock(m);
        Job first;
        Job second;
        start(first, locker(1));
        start(second, locker(2));
        co_await settle();

        unlock(m);
        cancel(first);
        co_await join(second);
        REQUIRE(order == std::vector<int>{2});
        REQUIRE_FALSE(m.held);
    };
    run(body());
}

// ============================================================================
// Job / JobSet
// ============================================================================

TEST_CASE("start schedules a job instead of running it inside the call", "[coroutine][job]") {
    bool started = false;
    auto job_fn  = [&]() -> Task<> {
        started = true;
        co_return;
    };
    auto body = [&]() -> Task<> {
        Job job;
        start(job, job_fn());
        REQUIRE_FALSE(started);
        REQUIRE(running(job));
        co_await join(job);
        REQUIRE(started);
        REQUIRE_FALSE(running(job));
    };
    run(body());
}

TEST_CASE("join rethrows the job's exception", "[coroutine][job]") {
    auto body = []() -> Task<> {
        Job job;
        start(job, throw_boom());
        bool threw = false;
        try {
            co_await join(job);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        REQUIRE(threw);
    };
    run(body());
}

TEST_CASE("cancel destroys a job wherever it is suspended", "[coroutine][job]") {
    struct Guard {
        bool& flag;
        ~Guard() {
            flag = true;
        }
    };
    bool  destroyed = false;
    Waker parked;
    auto  inner = [&]() -> Task<> {
        Guard g{destroyed};
        co_await park(parked);
    };
    auto outer = [&]() -> Task<> {
        co_await inner();
    };
    auto body = [&]() -> Task<> {
        Job job;
        start(job, outer());
        co_await settle();
        REQUIRE_FALSE(destroyed);
        cancel(job);
        REQUIRE(destroyed);
        REQUIRE_FALSE(running(job));
    };
    run(body());
}

TEST_CASE("JobSet jobs free themselves as they finish", "[coroutine][job]") {
    Waker wakers[2];
    auto  job_fn = [&](int idx) -> Task<> {
        co_await park(wakers[idx]);
    };
    auto body = [&]() -> Task<> {
        JobSet set;
        spawn(set, job_fn(0));
        spawn(set, job_fn(1));
        REQUIRE(set.count == 2);
        co_await settle();

        wake(wakers[1]);
        co_await settle();
        REQUIRE(set.count == 1);
        wake(wakers[0]);
        co_await join_all(set);
        REQUIRE(set.count == 0);
    };
    run(body());
}

TEST_CASE("destroying a JobSet cancels what is still running", "[coroutine][job]") {
    struct Guard {
        int& count;
        ~Guard() {
            count++;
        }
    };
    int   destroyed = 0;
    Waker parked[2];
    auto  job_fn = [&](int idx) -> Task<> {
        Guard g{destroyed};
        co_await park(parked[idx]);
    };
    auto body = [&]() -> Task<> {
        {
            JobSet set;
            spawn(set, job_fn(0));
            spawn(set, job_fn(1));
            co_await settle();
        }
        REQUIRE(destroyed == 2);
    };
    run(body());
}

// ============================================================================
// when_all
// ============================================================================

TEST_CASE("when_all joins items finishing out of order", "[coroutine][combinators]") {
    Waker            wakers[3];
    std::vector<int> finished;
    int              items[3] = {0, 1, 2};
    auto             item_fn  = [&](int& idx) -> Task<> {
        co_await park(wakers[idx]);
        finished.push_back(idx);
    };
    bool joined    = false;
    auto joiner_fn = [&]() -> Task<> {
        co_await when_all(TArrayView<int>{items, 3}, item_fn);
        joined = true;
    };
    auto body = [&]() -> Task<> {
        Job joiner;
        start(joiner, joiner_fn());
        co_await settle();
        REQUIRE(wakers[0]);
        REQUIRE(wakers[1]);
        REQUIRE(wakers[2]);

        wake(wakers[2]);
        co_await settle();
        REQUIRE_FALSE(joined);
        wake(wakers[0]);
        co_await settle();
        REQUIRE_FALSE(joined);
        wake(wakers[1]);
        co_await join(joiner);
        REQUIRE(joined);
        REQUIRE(finished == std::vector<int>{2, 0, 1});
    };
    run(body());
}

TEST_CASE("when_all completes when every item finishes at once", "[coroutine][combinators]") {
    int  items[3] = {1, 2, 3};
    int  sum      = 0;
    auto item_fn  = [&](int& v) -> Task<> {
        sum += v;
        co_return;
    };
    run(when_all(TArrayView<int>{items, 3}, item_fn));
    REQUIRE(sum == 6);
}

TEST_CASE("when_all rethrows once every item has finished", "[coroutine][combinators]") {
    int  items[2]  = {0, 1};
    int  completed = 0;
    auto item_fn   = [&](int& v) -> Task<> {
        if (v == 1) {
            throw std::runtime_error("boom");
        }
        completed++;
        co_return;
    };
    REQUIRE_THROWS_AS(run(when_all(TArrayView<int>{items, 2}, item_fn)), std::runtime_error);
    REQUIRE(completed == 1);
}

TEST_CASE("when_all runs the tasks it is given at once", "[coroutine][combinators]") {
    Waker waker;
    int   order   = 0;
    int   blocked = 0;
    int   waking  = 0;
    auto  blocks  = [&]() -> Task<> {
        co_await park(waker);
        blocked = ++order;
    };
    auto wakes = [&]() -> Task<> {
        waking = ++order;
        wake(waker);
        co_return;
    };
    run(when_all(blocks(), wakes()));
    CHECK(waking == 1);
    CHECK(blocked == 2);
}

// ============================================================================
// Generator
// ============================================================================

TEST_CASE("Generator yields values via range-for", "[coroutine]") {
    auto gen = []() -> Generator<int> {
        co_yield 1;
        co_yield 2;
        co_yield 3;
    }();

    int sum = 0;
    for (auto& val : gen) {
        sum += val;
    }
    REQUIRE(sum == 6);
}

TEST_CASE("Generator next() API", "[coroutine]") {
    auto gen = []() -> Generator<int> {
        co_yield 10;
        co_yield 20;
    }();

    auto a = gen.next();
    REQUIRE(a.has_value());
    REQUIRE(a.value() == 10);

    auto b = gen.next();
    REQUIRE(b.has_value());
    REQUIRE(b.value() == 20);

    auto c = gen.next();
    REQUIRE_FALSE(c.has_value());
}

TEST_CASE("Generator empty", "[coroutine]") {
    auto gen = []() -> Generator<int> {
        co_return;
    }();

    auto val = gen.next();
    REQUIRE_FALSE(val.has_value());

    int  count = 0;
    auto gen2  = []() -> Generator<int> {
        co_return;
    }();
    for (auto& v : gen2) {
        (void)v;
        count++;
    }
    REQUIRE(count == 0);
}

TEST_CASE("Generator sequence with parameter", "[coroutine]") {
    auto range = [](int start, int end) -> Generator<int> {
        for (int i = start; i < end; i++) {
            co_yield i;
        }
    };

    int expected = 0;
    for (auto& val : range(0, 5)) {
        REQUIRE(val == expected);
        expected++;
    }
    REQUIRE(expected == 5);
}

TEST_CASE("Generator early destruction", "[coroutine]") {
    bool destroyed = false;
    struct Guard {
        bool& flag;
        ~Guard() {
            flag = true;
        }
    };

    {
        auto gen_fn = [&]() -> Generator<int> {
            Guard g{destroyed};
            co_yield 1;
            co_yield 2;
        };
        auto gen = gen_fn();
        auto val = gen.next();
        REQUIRE(val.has_value());
        REQUIRE(val.value() == 1);
    }
    REQUIRE(destroyed);
}

// ZoneProbe repeats tracy's zone end check (see plexdb.coroutine.fiber) next to a real zone.
namespace {
    struct ZoneProbe {
        static std::map<const char*, std::vector<ZoneProbe*>>& stacks() {
            static std::map<const char*, std::vector<ZoneProbe*>> s;
            return s;
        }
        const char* ctx;

        ZoneProbe()
            : ctx(fiber::current()) {
            if constexpr (fiber::enabled) {
                stacks()[ctx].push_back(this);
            }
        }
        ZoneProbe(const ZoneProbe&) = delete;
        ~ZoneProbe() {
            if constexpr (fiber::enabled) {
                auto& s = stacks()[ctx];
                CHECK(fiber::current() == ctx);
                REQUIRE(!s.empty());
                CHECK(s.back() == this);
                s.pop_back();
            }
        }
    };

    void require_fiber_state_balanced() {
        REQUIRE(fiber::idle());
        for (auto& [ctx, s] : ZoneProbe::stacks()) {
            REQUIRE(s.empty());
        }
    }
}

TEST_CASE("tracy fibers: a wake from another coroutine keeps both fibers' zones balanced", "[coroutine][tracy]") {
    Waker parked{};

    auto waiting_fn = [&]() -> Task<> {
        ZoneScopedN("waiting");
        ZoneProbe probe;
        co_await park(parked);
        {
            ZoneScopedN("waiting::between");
            ZoneProbe between;
        }
        co_await park(parked);
    };
    auto child_fn = [&]() -> Task<int> {
        ZoneScopedN("releasing::child");
        ZoneProbe probe;
        co_return 1;
    };
    auto releasing_fn = [&]() -> Task<> {
        ZoneScopedN("releasing");
        ZoneProbe probe;
        co_await child_fn();
        wake(parked);
        ZoneNamedN(after_zone, "releasing::after", true);
        ZoneProbe after;
        co_await child_fn();
    };
    auto body = [&]() -> Task<> {
        Job waiting;
        Job releasing;
        start(waiting, waiting_fn());
        co_await settle();
        REQUIRE(parked);

        start(releasing, releasing_fn());
        co_await join(releasing);
        co_await settle();
        REQUIRE(running(waiting));

        wake(parked);
        co_await join(waiting);
    };
    run(body());
    require_fiber_state_balanced();
}

TEST_CASE("tracy fibers: when_all children with zones complete out of order", "[coroutine][tracy][combinators]") {
    Waker wakers[3]{};
    int   items[3] = {0, 1, 2};

    auto make = [&](int& idx) -> Task<> {
        ZoneScopedN("child");
        ZoneProbe probe;
        co_await park(wakers[idx]);
        ZoneNamedN(after_zone, "child::after", true);
        ZoneProbe after;
    };
    auto joiner_fn = [&]() -> Task<> {
        ZoneScopedN("joiner");
        ZoneProbe probe;
        co_await when_all(TArrayView<int>{items, 3}, make);
        ZoneNamedN(after_zone, "joiner::after", true);
        ZoneProbe after;
    };
    auto body = [&]() -> Task<> {
        Job joiner;
        start(joiner, joiner_fn());
        co_await settle();

        wake(wakers[1]);
        wake(wakers[2]);
        co_await settle();
        REQUIRE(running(joiner));
        wake(wakers[0]);
        co_await join(joiner);
    };
    run(body());
    require_fiber_state_balanced();
}

TEST_CASE("tracy fibers: cancelling a suspended job ends its zones in its own fiber", "[coroutine][tracy]") {
    Waker parked{};

    auto inner_fn = [&]() -> Task<> {
        ZoneScopedN("victim::inner");
        ZoneProbe probe;
        co_await park(parked);
    };
    auto victim_fn = [&]() -> Task<> {
        ZoneScopedN("victim");
        ZoneProbe probe;
        co_await inner_fn();
    };
    auto body = [&]() -> Task<> {
        Job victim;
        start(victim, victim_fn());
        co_await settle();
        REQUIRE(parked);

        ZoneScopedN("killer");
        ZoneProbe probe;
        cancel(victim);
        ZoneNamedN(after_zone, "killer::after", true);
        ZoneProbe after;
    };
    run(body());
    require_fiber_state_balanced();
}

TEST_CASE("tracy fibers: a job started inside another coroutine", "[coroutine][tracy]") {
    Waker parked{};
    Job   started;

    auto started_fn = [&]() -> Task<> {
        ZoneScopedN("started");
        ZoneProbe probe;
        co_await park(parked);
        ZoneNamedN(after_zone, "started::after", true);
        ZoneProbe after;
    };
    auto outer_fn = [&]() -> Task<> {
        ZoneScopedN("outer");
        ZoneProbe probe;
        start(started, started_fn());
        co_await settle();
        ZoneNamedN(after_zone, "outer::after", true);
        ZoneProbe after;
    };
    auto body = [&]() -> Task<> {
        co_await outer_fn();
        REQUIRE(running(started));
        wake(parked);
        co_await join(started);
    };
    run(body());
    require_fiber_state_balanced();
}

// ============================================================================
// Debug frames
// ============================================================================

static Task<AutoString8> resolve_own_frame_name() {
    co_return plexdb::debug::frame_function(*plexdb::debug::g_async_frame);
}

static Task<bool> await_own_frame_name() {
    const AutoString8 name = co_await resolve_own_frame_name();
    co_return contains(String8{name}, String8{"resolve_own_frame_name"});
}

static bool frame_names_its_coroutine() {
    return run(await_own_frame_name());
}

TEST_CASE("Debug frame resolves to the coroutine that created it", "[coroutine][debug]") {
    if constexpr (!k_debug) {
        SKIP("async frames exist only in debug builds");
    }
    CHECK(frame_names_its_coroutine());
}

TEST_CASE("Debug frames resolve concurrently from several threads", "[coroutine][debug][threads]") {
    if constexpr (!k_debug) {
        SKIP("async frames exist only in debug builds");
    }
    constexpr U64 k_rounds = 50;
    U64           resolved[2]{};
    {
        auto resolve = [](U64& out) {
            for (U64 i = 0; i < k_rounds; i++) {
                out += frame_names_its_coroutine();
            }
        };
        threads::Thread a = threads::launch("frames-a", [&]() { resolve(resolved[0]); });
        threads::Thread b = threads::launch("frames-b", [&]() { resolve(resolved[1]); });
    }
    CHECK(resolved[0] == k_rounds);
    CHECK(resolved[1] == k_rounds);
}

TEST_CASE("tracy fibers: a fiber's name stays readable after its frame is freed", "[coroutine][tracy]") {
    if constexpr (fiber::enabled) {
        Waker       parked{};
        const char* name  = nullptr;
        const void* frame = nullptr;
        auto        first = [&]() -> Task<> {
            name = fiber::current();
            co_await park(parked);
        };
        auto again = [&]() -> Task<> {
            co_await park(parked);
        };
        auto body = [&]() -> Task<> {
            {
                Job job;
                start(job, first());
                co_await settle();
                // a task runs in its job's fiber
                frame = job.frame.address();
                cancel(job);
            }
            REQUIRE(name != nullptr);
            CHECK(name == fiber::name_for(frame));

            // a new frame of the same size usually reuses the freed address and its bytes
            Job job;
            start(job, again());
            co_await settle();
            CHECK(std::string_view(name).size() == 2 + sizeof(void*) * 2);
            CHECK(std::string_view(name).starts_with("0x"));
            cancel(job);
        };
        run(body());
    }
    require_fiber_state_balanced();
}
