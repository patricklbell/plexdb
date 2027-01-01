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
import plexdb.test.throwing_asserts;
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

TEST_CASE("a finished task has its result without a coroutine", "[coroutine]") {
    Task<int> task = finished_task(20);
    CHECK(task.await_ready());
    Task<int> moved = move(task);
    CHECK(run(move(moved)) == 20);
    run(finished_task());
}

TEST_CASE("map_result maps a result that is there and one that is waited for", "[coroutine]") {
    WaitQueue queue;
    auto      source = [&](bool waits) -> Task<int> {
        if (!waits) {
            return finished_task(20);
        }
        return [](WaitQueue& q) -> Task<int> {
            co_await wait(q);
            co_return 20;
        }(queue);
    };
    auto twice = [](int x) {
        return x * 2 + 0.5;
    };

    Task<double> mapped = map_result(source(false), twice);
    CHECK(mapped.await_ready());
    CHECK(run(move(mapped)) == 40.5);

    double result = 0;
    auto   waits  = [&]() -> Task<> {
        result = co_await map_result(source(true), twice);
    };
    run([&]() -> Task<> {
        JobSet jobs;
        start(jobs, waits());
        co_await settle();
        CHECK(result == 0);
        wake_all(queue);
        co_await join(jobs);
    }());
    CHECK(result == 40.5);
}

TEST_CASE("map_result rethrows its task's exception", "[coroutine]") {
    auto fails = []() -> Task<int> {
        co_await throw_boom();
        co_return 1;
    };
    CHECK_THROWS_AS(run(map_result(fails(), [](int x) { return x + 1; })), std::runtime_error);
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

TEST_CASE("run rethrows the main task's exception", "[coroutine]") {
    REQUIRE_THROWS_AS(run(throw_boom()), std::runtime_error);
}

// ============================================================================
// Scheduler
// ============================================================================

TEST_CASE("a woken coroutine runs after its waker, not inside it", "[coroutine][scheduler]") {
    WaitQueue        parked;
    std::vector<int> order;
    auto             waiting_fn = [&]() -> Task<> {
        co_await wait(parked);
        order.push_back(2);
    };
    auto body = [&]() -> Task<> {
        JobSet waiting;
        start(waiting, waiting_fn());
        co_await settle();
        REQUIRE(!empty(parked));

        wake_all(parked);
        REQUIRE(empty(parked));
        order.push_back(1);
        co_await join(waiting);
        order.push_back(3);
    };
    run(body());
    REQUIRE(order == std::vector<int>{1, 2, 3});
}

TEST_CASE("a woken coroutine may free the job that woke it", "[coroutine][scheduler]") {
    auto body = []() -> Task<> {
        WaitQueue             idle;
        bool                  work_done  = false;
        bool                  after_wake = false;
        std::optional<JobSet> worker{std::in_place};
        auto                  worker_fn = [&]() -> Task<> {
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

TEST_CASE("a job started outside run() runs in the next one", "[coroutine][scheduler]") {
    JobSet jobs;
    bool   ran    = false;
    auto   job_fn = [&]() -> Task<> {
        ran = true;
        co_return;
    };
    start(jobs, job_fn());
    REQUIRE_FALSE(ran);
    run(join(jobs));
    REQUIRE(ran);
}

TEST_CASE("run asserts that no job outlives the main task", "[coroutine][scheduler]") {
    if constexpr (!k_debug) {
        SKIP("assert_true is compiled out");
    }
    WaitQueue   never;
    JobSet      jobs;
    const char* reason = "";
    auto        waits  = [&]() -> Task<> {
        co_await wait(never);
    };
    auto body = [&]() -> Task<> {
        start(jobs, waits());
        co_return;
    };
    {
        ThrowingAsserts throwing;
        try {
            run(body());
        } catch (const AssertFailed& failed) {
            reason = failed.message;
        }
    }
    cancel(jobs);
    CHECK(std::string_view(reason).starts_with("coroutine::run: the main task ended before a job"));
    run(finished_task());
}

TEST_CASE("yield lets other ready coroutines run first", "[coroutine][scheduler]") {
    std::vector<int> order;
    auto             other_fn = [&]() -> Task<> {
        order.push_back(1);
        co_return;
    };
    auto body = [&]() -> Task<> {
        JobSet other;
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
// WaitQueue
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
            start(set, waiter(i));
        }
        co_await settle();
        REQUIRE(waiter_count(q) == 3);

        wake_one(q);
        co_await settle();
        REQUIRE(order == std::vector<int>{0});

        wake_all(q);
        co_await join(set);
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
        start(set, waiter());
        start(set, waiter());
        co_await settle();
        REQUIRE(waiter_count(q) == 2);
        cancel(set);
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
        JobSet first;
        JobSet second;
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

TEST_CASE("wait checks its condition now and after every wake", "[coroutine][sync]") {
    WaitQueue q;
    int       value  = 0;
    bool      waited = false;
    auto      waiter = [&]() -> Task<> {
        co_await wait(q, [&] { return value >= 2; });
        waited = true;
    };
    auto body = [&]() -> Task<> {
        JobSet jobs;
        start(jobs, waiter());
        for (int i = 1; i <= 2; i++) {
            co_await settle();
            REQUIRE_FALSE(waited);
            value = i;
            wake_all(q);
        }
        co_await join(jobs);
        REQUIRE(waited);
        co_await wait(q, [&] { return value >= 2; });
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
        LockGuard guard = co_await lock(m);
        order.push_back(id);
    };
    auto body = [&]() -> Task<> {
        leave_locked(co_await lock(m));
        JobSet set;
        start(set, locker(1));
        start(set, locker(2));
        co_await settle();
        REQUIRE(waiter_count(m.waiters) == 2);

        unlock(m);
        // handed straight to the first waiter: nobody arriving meanwhile can take it
        REQUIRE(m.held);
        REQUIRE_FALSE(try_lock(m));

        co_await join(set);
        REQUIRE(order == std::vector<int>{1, 2});
        REQUIRE_FALSE(m.held);
    };
    run(body());
}

TEST_CASE("LockGuard releases the lock when its coroutine is destroyed", "[coroutine][sync]") {
    Mutex     m;
    WaitQueue parked;
    auto      holder = [&]() -> Task<> {
        LockGuard guard = co_await lock(m);
        co_await wait(parked);
    };
    auto body = [&]() -> Task<> {
        JobSet job;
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
        LockGuard guard = co_await lock(m);
        order.push_back(id);
    };
    auto body = [&]() -> Task<> {
        leave_locked(co_await lock(m));
        JobSet first;
        JobSet second;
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
// JobSet
// ============================================================================

TEST_CASE("start schedules a job instead of running it inside the call", "[coroutine][job]") {
    bool started = false;
    auto job_fn  = [&]() -> Task<> {
        started = true;
        co_return;
    };
    auto body = [&]() -> Task<> {
        JobSet job;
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
        JobSet job;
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
    bool      destroyed = false;
    WaitQueue parked;
    auto      inner = [&]() -> Task<> {
        Guard g{destroyed};
        co_await wait(parked);
    };
    auto outer = [&]() -> Task<> {
        co_await inner();
    };
    auto body = [&]() -> Task<> {
        JobSet job;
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
    WaitQueue queues[2];
    auto      job_fn = [&](int idx) -> Task<> {
        co_await wait(queues[idx]);
    };
    auto body = [&]() -> Task<> {
        JobSet set;
        start(set, job_fn(0));
        start(set, job_fn(1));
        REQUIRE(set.count == 2);
        co_await settle();

        wake_all(queues[1]);
        co_await settle();
        REQUIRE(set.count == 1);
        wake_all(queues[0]);
        co_await join(set);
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
    int       destroyed = 0;
    WaitQueue parked[2];
    auto      job_fn = [&](int idx) -> Task<> {
        Guard g{destroyed};
        co_await wait(parked[idx]);
    };
    auto body = [&]() -> Task<> {
        {
            JobSet set;
            start(set, job_fn(0));
            start(set, job_fn(1));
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
    WaitQueue        queues[3];
    std::vector<int> finished;
    int              items[3] = {0, 1, 2};
    auto             item_fn  = [&](int& idx) -> Task<> {
        co_await wait(queues[idx]);
        finished.push_back(idx);
    };
    bool joined    = false;
    auto joiner_fn = [&]() -> Task<> {
        co_await when_all(TArrayView<int>{items, 3}, item_fn);
        joined = true;
    };
    auto body = [&]() -> Task<> {
        JobSet joiner;
        start(joiner, joiner_fn());
        co_await settle();
        REQUIRE(!empty(queues[0]));
        REQUIRE(!empty(queues[1]));
        REQUIRE(!empty(queues[2]));

        wake_all(queues[2]);
        co_await settle();
        REQUIRE_FALSE(joined);
        wake_all(queues[0]);
        co_await settle();
        REQUIRE_FALSE(joined);
        wake_all(queues[1]);
        co_await join(joiner);
        REQUIRE(joined);
        REQUIRE(finished == std::vector<int>{2, 0, 1});
    };
    run(body());
}

TEST_CASE("when_all returns both results", "[coroutine][combinators]") {
    WaitQueue queue;
    auto      waits = [&]() -> Task<int> {
        co_await wait(queue);
        co_return 1;
    };
    auto wakes = [&]() -> Task<AutoString8> {
        wake_all(queue);
        co_return AutoString8("two");
    };
    auto body = [&]() -> Task<> {
        auto [a, b] = co_await when_all(waits(), wakes());
        CHECK(a == 1);
        CHECK(b == "two");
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
    WaitQueue waker;
    int       order   = 0;
    int       blocked = 0;
    int       waking  = 0;
    auto      blocks  = [&]() -> Task<> {
        co_await wait(waker);
        blocked = ++order;
    };
    auto wakes = [&]() -> Task<> {
        waking = ++order;
        wake_all(waker);
        co_return;
    };
    run(when_all(blocks(), wakes()));
    CHECK(waking == 1);
    CHECK(blocked == 2);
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
    WaitQueue parked{};

    auto waiting_fn = [&]() -> Task<> {
        ZoneScopedN("waiting");
        ZoneProbe probe;
        co_await wait(parked);
        {
            ZoneScopedN("waiting::between");
            ZoneProbe between;
        }
        co_await wait(parked);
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
        wake_all(parked);
        ZoneNamedN(after_zone, "releasing::after", true);
        ZoneProbe after;
        co_await child_fn();
    };
    auto body = [&]() -> Task<> {
        JobSet waiting;
        JobSet releasing;
        start(waiting, waiting_fn());
        co_await settle();
        REQUIRE(!empty(parked));

        start(releasing, releasing_fn());
        co_await join(releasing);
        co_await settle();
        REQUIRE(running(waiting));

        wake_all(parked);
        co_await join(waiting);
    };
    run(body());
    require_fiber_state_balanced();
}

TEST_CASE("tracy fibers: when_all children with zones complete out of order", "[coroutine][tracy][combinators]") {
    WaitQueue queues[3]{};
    int       items[3] = {0, 1, 2};

    auto make = [&](int& idx) -> Task<> {
        ZoneScopedN("child");
        ZoneProbe probe;
        co_await wait(queues[idx]);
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
        JobSet joiner;
        start(joiner, joiner_fn());
        co_await settle();

        wake_all(queues[1]);
        wake_all(queues[2]);
        co_await settle();
        REQUIRE(running(joiner));
        wake_all(queues[0]);
        co_await join(joiner);
    };
    run(body());
    require_fiber_state_balanced();
}

TEST_CASE("tracy fibers: cancelling a suspended job ends its zones in its own fiber", "[coroutine][tracy]") {
    WaitQueue parked{};

    auto inner_fn = [&]() -> Task<> {
        ZoneScopedN("victim::inner");
        ZoneProbe probe;
        co_await wait(parked);
    };
    auto victim_fn = [&]() -> Task<> {
        ZoneScopedN("victim");
        ZoneProbe probe;
        co_await inner_fn();
    };
    auto body = [&]() -> Task<> {
        JobSet victim;
        start(victim, victim_fn());
        co_await settle();
        REQUIRE(!empty(parked));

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
    WaitQueue parked{};
    JobSet    started;

    auto started_fn = [&]() -> Task<> {
        ZoneScopedN("started");
        ZoneProbe probe;
        co_await wait(parked);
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
        wake_all(parked);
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
        WaitQueue   parked{};
        const char* name  = nullptr;
        const void* frame = nullptr;
        auto        first = [&]() -> Task<> {
            name = fiber::current();
            co_await wait(parked);
        };
        auto again = [&]() -> Task<> {
            co_await wait(parked);
        };
        auto body = [&]() -> Task<> {
            {
                JobSet job;
                start(job, first());
                co_await settle();
                // a task runs in its job's fiber
                frame = std::coroutine_handle<std::remove_pointer_t<decltype(job.head)>>::from_promise(*job.head).address();
                cancel(job);
            }
            REQUIRE(name != nullptr);
            CHECK(name == fiber::name_for(frame));

            // a new frame of the same size usually reuses the freed address and its bytes
            JobSet job;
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
