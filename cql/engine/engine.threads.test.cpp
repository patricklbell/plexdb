#include <catch2/catch_test_macros.hpp>
#include <coroutine>

import plexdb.base;
import plexdb.os;
import plexdb.aio;
import plexdb.pager;
import plexdb.pager.types;
import plexdb.threads;
import plexdb.coroutine;
import plexdb.test.pager_helpers;

import cql.engine;
import cql.parsers;

using namespace plexdb;
using namespace cql;

namespace {
    struct WorkloadResult {
        U64 succeeded = 0;
        U64 failed    = 0;
    };

    coroutine::Task<bool> run(engine::ShardStorage& shard, engine::Catalog& catalog, String8 cql) {
        auto pr = parsers::parse(cql);
        if (!pr.statement) {
            co_return false;
        }
        AutoString8 keyspace{""};
        auto        result = co_await engine::execute(shard, catalog, *pr.statement, keyspace);
        pager::end(result.read_tx);
        co_return result.status == engine::ExecutionStatus::Success;
    }

    // DDL (schema publishing), writes calling a builtin function, point reads, system tables
    // and a prepare: the paths that touch process-wide state.
    coroutine::Task<> workload(engine::ShardStorage& shard, engine::Catalog& catalog, WorkloadResult& out) {
        auto record = [&out](bool ok) {
            ok ? out.succeeded++ : out.failed++;
        };
        record(co_await run(shard, catalog, "CREATE KEYSPACE ks;"));
        record(co_await run(shard, catalog, "CREATE TABLE ks.t (k int PRIMARY KEY, v text, id uuid);"));
        for (U64 i = 0; i < 200; i++) {
            AutoString8 insert = AutoString8(fmt("INSERT INTO ks.t (k, v, id) VALUES (%llu, 'value', uuid());", (unsigned long long)i));
            record(co_await run(shard, catalog, String8(insert)));
            AutoString8 select = AutoString8(fmt("SELECT v FROM ks.t WHERE k = %llu;", (unsigned long long)i));
            record(co_await run(shard, catalog, String8(select)));
            if (i % 50 == 0) {
                AutoString8 ddl = AutoString8(fmt("CREATE TABLE ks.t%llu (k int PRIMARY KEY);", (unsigned long long)i));
                record(co_await run(shard, catalog, String8(ddl)));
                record(co_await run(shard, catalog, "SELECT * FROM system_schema.tables;"));
            }
        }
        record(engine::prepare(catalog, "SELECT v FROM ks.t WHERE k = ?;", "").status == engine::ExecutionStatus::Success);
    }

    // One complete database, with its own file, pager, catalog and event loop.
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
        auto*                catalog = new (os::allocate_zero(sizeof(engine::Catalog))) engine::Catalog{};
        engine::ShardStorage shard{.pager = &p, .virtual_tables = {}};
        aio::run(poll, engine::load_catalog(*catalog, p), consumer);
        aio::run(poll, workload(shard, *catalog, out), consumer);

        catalog->~Catalog();
        os::deallocate(catalog);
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
