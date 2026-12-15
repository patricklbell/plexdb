#include <catch2/catch_test_macros.hpp>
#include <coroutine>
#include <new>

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.pager;
import plexdb.pager.types;
import plexdb.threads;
import plexdb.coroutine;
import plexdb.test.pager_helpers;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.engine;
import cql.prepared;
import cql.parsers;
import cql.test.engine_helpers;

using namespace plexdb;
using namespace cql;

namespace {
    struct WorkloadResult {
        U64 succeeded = 0;
        U64 failed    = 0;
    };

    coroutine::Task<bool> run(engine::Database& database, String8 cql) {
        auto pr = parsers::parse(cql);
        if (!pr.statement) {
            co_return false;
        }
        auto result = co_await engine::execute(database, *pr.statement, "", test::discard_rows());
        co_return !type_matches_tag<engine::Failure>(result);
    }

    // DDL (schema publishing), writes calling a builtin function, point reads, system tables
    // and a prepare: the paths that touch process-wide state.
    coroutine::Task<> workload(engine::Database& database, prepared::PreparedCache& cache, WorkloadResult& out) {
        auto record = [&out](bool ok) {
            ok ? out.succeeded++ : out.failed++;
        };
        record(co_await run(database, "CREATE KEYSPACE ks;"));
        record(co_await run(database, "CREATE TABLE ks.t (k int PRIMARY KEY, v text, id uuid);"));
        for (U64 i = 0; i < 200; i++) {
            AutoString8 insert = AutoString8(fmt("INSERT INTO ks.t (k, v, id) VALUES (%llu, 'value', uuid());", (unsigned long long)i));
            record(co_await run(database, String8(insert)));
            AutoString8 select = AutoString8(fmt("SELECT v FROM ks.t WHERE k = %llu;", (unsigned long long)i));
            record(co_await run(database, String8(select)));
            if (i % 50 == 0) {
                AutoString8 ddl = AutoString8(fmt("CREATE TABLE ks.t%llu (k int PRIMARY KEY);", (unsigned long long)i));
                record(co_await run(database, String8(ddl)));
                record(co_await run(database, "SELECT * FROM system_schema.tables;"));
            }
        }
        record(type_matches_tag<prepared::Prepared>(prepared::prepare(cache, database, "SELECT v FROM ks.t WHERE k = ?;", "")));
    }

    // One complete database, with its own file, pager, schema and event loop.
    void run_database(WorkloadResult& out) {
        threads::Context context{.arenas = {}, .is_main = false};
        threads::equip(&context);

        auto               io = aio::create_sync_file_io_context();
        aio::EventConsumer consumer{};
        os::Poll           poll{};

        os::Handle file = os::file_tmp();
        os::Handle wal  = os::file_tmp();
        Pager      p;
        aio::run(poll, pager::open(p, io, pager::PagerFiles{
                                              .db = file, .wal = {wal, os::zero_handle()}
        },
                                   TEST_PAGER_CONFIG),
                 consumer);
        aio::run(poll, engine::create_database(p), consumer);

        // @note heap: the prepared cache is large for a thread stack
        auto*            cache = new (os::allocate_zero(sizeof(prepared::PreparedCache))) prepared::PreparedCache{};
        engine::Database database{.pager = &p, .schemas = {}, .node = {}, .timestamp_clock = {}};
        aio::run(poll, engine::load_schema(database), consumer);
        aio::run(poll, workload(database, *cache, out), consumer);

        database = engine::Database{};
        cache->~PreparedCache();
        os::deallocate(cache);
        aio::run(poll, pager::close(p), consumer);
        os::file_close(file);
        os::file_close(wal);
    }
}

TEST_CASE("Independent databases run concurrently on separate threads", "[cql.engine][threads]") {
    WorkloadResult a{};
    WorkloadResult b{};
    {
        threads::Thread ta = threads::launch("db-a", [&a]() { run_database(a); });
        threads::Thread tb = threads::launch("db-b", [&b]() { run_database(b); });
    }
    CHECK(a.failed == 0);
    CHECK(b.failed == 0);
    CHECK(a.succeeded > 400);
    CHECK(a.succeeded == b.succeeded);
}
