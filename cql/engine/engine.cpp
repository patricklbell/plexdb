module;
#include <coroutine>

module cql.engine;

import plexdb.pager;
import plexdb.tagged_union;

import cql.engine.ddl;
import cql.engine.evaluator;
import cql.engine.lookup;
import cql.engine.mutation;
import cql.engine.select;
import cql.parsers;

namespace cql::engine {
    // ========================================================================
    // statement access
    //   Every statement type is listed in exactly one class. The class decides the transaction a
    //   statement runs in and the module that runs it; an unlisted type does not compile.
    // ========================================================================
    enum class StatementAccess : U8 {
        Session,
        Read,
        Write,
        Exclusive,
    };

    using SessionStatements   = TypeList<UseKeyspace>;
    using ReadStatements      = TypeList<Select>;
    using WriteStatements     = TypeList<Insert, Update, Delete, Batch>;
    using ExclusiveStatements = TypeList<
        CreateKeyspace, AlterKeyspace, DropKeyspace,
        CreateTable, AlterTable, DropTable, TruncateTable,
        CreateIndex, DropIndex,
        CreateType, AlterType, DropType>;

    template<typename T>
    static constexpr StatementAccess access_of() {
        if constexpr (IsInTypeList<T, SessionStatements>) {
            return StatementAccess::Session;
        } else if constexpr (IsInTypeList<T, ReadStatements>) {
            return StatementAccess::Read;
        } else if constexpr (IsInTypeList<T, WriteStatements>) {
            return StatementAccess::Write;
        } else {
            static_assert(IsInTypeList<T, ExclusiveStatements>, "statement type has no access class");
            return StatementAccess::Exclusive;
        }
    }

    static StatementAccess access_of(const Statement& statement) {
        return visit(statement.value, []<typename T>(const T&) { return access_of<T>(); });
    }

    static ExecutionResult execute_use(schema::Schema& schema, const UseKeyspace& stmt) {
        if (!is_system_keyspace(stmt.keyspace) && schema::read_keyspace(schema, stmt.keyspace).value == nullptr) {
            return create_keyspace_not_found(stmt.keyspace);
        }
        return KeyspaceSet{.keyspace = AutoString8(stmt.keyspace)};
    }

    // Runs `statement` once the transaction its access class needs is open.
    static coroutine::Task<ExecutionResult> run(ShardStorage& shard, schema::Schema& schema, pager::Tx tx, const Statement& statement, String8 keyspace, RowSink sink) {
        co_return co_await visit(statement.value, [&shard, &schema, tx, keyspace, sink]<typename T>(const T& stmt) -> coroutine::Task<ExecutionResult> {
            constexpr StatementAccess access = access_of<T>();
            if constexpr (access == StatementAccess::Session) {
                co_return execute_use(schema, stmt);
            } else if constexpr (access == StatementAccess::Read) {
                co_return co_await execute_select(shard, schema, tx, stmt, EvalContext{}, keyspace, sink);
            } else if constexpr (access == StatementAccess::Write) {
                co_return co_await execute_mutation(schema, tx, EvalContext{}, keyspace, stmt);
            } else {
                co_return co_await execute_ddl(schema, tx, keyspace, stmt);
            }
        });
    }

    coroutine::Task<ExecutionResult> execute(ShardStorage& shard, Catalog& catalog, const Statement& statement, String8 keyspace, RowSink sink) {
        // @note an exclusive write keeps every other request out until its schema version is
        // published, so each request pins the version its pager state was written with
        switch (access_of(statement)) {
            case StatementAccess::Session: {
                SchemaPin schema = pin(catalog.schemas);
                co_return co_await run(shard, schema.version->schema, pager::Tx{}, statement, keyspace, sink);
            }
            case StatementAccess::Read: {
                pager::ReadTx tx     = co_await pager::begin_read(*shard.pager);
                SchemaPin     schema = pin(catalog.schemas);
                co_return co_await run(shard, schema.version->schema, tx.handle, statement, keyspace, sink);
            }
            case StatementAccess::Write: {
                pager::WriteTx  tx     = co_await pager::begin_write(*shard.pager, pager::WriteKind::Normal);
                SchemaPin       schema = pin(catalog.schemas);
                ExecutionResult result = co_await run(shard, schema.version->schema, tx.handle, statement, keyspace, sink);
                if (type_matches_tag<Failure>(result)) {
                    co_await pager::abort(tx);
                } else {
                    co_await pager::commit(tx);
                }
                co_return result;
            }
            case StatementAccess::Exclusive: {
                pager::WriteTx  tx     = co_await pager::begin_write(*shard.pager, pager::WriteKind::Exclusive);
                SchemaPin       next   = co_await load_schema_version(tx.handle);
                U64             loaded = next.version->schema.version;
                ExecutionResult result = co_await run(shard, next.version->schema, tx.handle, statement, keyspace, sink);
                if (type_matches_tag<Failure>(result)) {
                    co_await pager::abort(tx);
                    co_return result;
                }
                pager::Held held = co_await pager::commit_and_hold(tx);
                if (next.version->schema.version != loaded) {
                    publish(catalog.schemas, move(next));
                }
                co_return result;
            }
        }
        assert_true_always(false, "unhandled statement access");
        co_return create_server_error("unhandled statement access");
    }

    coroutine::Task<ExecutionResult> execute(ShardStorage& shard, Catalog& catalog, Statement& statement, DynamicArray<Term>&& bound_values, String8 keyspace, RowSink sink) {
        AutoString8 bind_error = bind_values_to_statement(statement, bound_values);
        if (bind_error.length > 0) {
            co_return create_invalid(move(bind_error));
        }
        co_return co_await execute(shard, catalog, statement, keyspace, sink);
    }

    coroutine::Task<ExecutionResult> execute(ShardStorage& shard, Catalog& catalog, U64 prepared_id, DynamicArray<Term>&& bound_values, RowSink sink) {
        auto* entry = try_get_prepared(catalog, prepared_id);
        if (entry == nullptr) {
            co_return Failure{.status = ExecutionStatus::Invalid, .message = AutoString8("Prepared statement not found")};
        }
        auto pr = parsers::parse(String8(entry->query_string));
        if (!pr.statement) {
            co_return Failure{.status = ExecutionStatus::ServerError, .message = AutoString8("Failed to re-parse prepared query")};
        }
        qualify_statement(*pr.statement, String8(entry->prepare_keyspace));
        co_return co_await execute(shard, catalog, *pr.statement, move(bound_values), String8(entry->prepare_keyspace), sink);
    }
}
