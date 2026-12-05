module;
#include <coroutine>

module cql.engine;

import plexdb.pager;
import plexdb.pager.types;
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
        SchemaChange,
    };

    using SessionStatements      = TypeList<UseKeyspace>;
    using ReadStatements         = TypeList<Select>;
    using WriteStatements        = TypeList<Insert, Update, Delete, Batch>;
    using SchemaChangeStatements = TypeList<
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
            static_assert(IsInTypeList<T, SchemaChangeStatements>, "statement type has no access class");
            return StatementAccess::SchemaChange;
        }
    }

    static ExecutionResult execute_use(schema::Schema& schema, const UseKeyspace& stmt) {
        if (!is_system_keyspace(stmt.keyspace) && schema::read_keyspace(schema, stmt.keyspace).value == nullptr) {
            return create_keyspace_not_found(stmt.keyspace);
        }
        return KeyspaceSet{.keyspace = AutoString8(stmt.keyspace)};
    }

    static coroutine::Task<ExecutionResult> execute_read(ShardStorage& shard, Catalog& catalog, const Select& stmt, String8 keyspace, RowSink sink) {
        pager::ReadTx tx = co_await pager::begin_read(*shard.pager);
        prune(catalog.schemas, pager::oldest_snapshot(*shard.pager));
        SchemaPin schema = pin_at(catalog.schemas, pager::read_snapshot(tx));
        co_return co_await execute_select(shard, schema.version->schema, tx.handle, stmt, EvalContext{}, keyspace, sink);
    }

    template<typename T>
    static coroutine::Task<ExecutionResult> execute_write(ShardStorage& shard, Catalog& catalog, const T& stmt, String8 keyspace) {
        // @note writers run one at a time and see every earlier commit, so they use the newest version
        pager::WriteTx  tx     = co_await pager::begin_write(*shard.pager);
        SchemaPin       schema = pin(catalog.schemas);
        ExecutionResult result = co_await execute_mutation(schema.version->schema, tx.handle, EvalContext{}, keyspace, stmt);
        if (type_matches_tag<Failure>(result)) {
            co_await pager::abort(move(tx));
        } else {
            co_await pager::commit(move(tx));
        }
        co_return result;
    }

    template<typename T>
    static coroutine::Task<ExecutionResult> execute_schema_change(ShardStorage& shard, Catalog& catalog, const T& stmt, String8 keyspace) {
        pager::WriteTx  tx     = co_await pager::begin_write(*shard.pager);
        SchemaPin       next   = co_await load_schema_version(tx.handle);
        U64             loaded = next.version->schema.version;
        ExecutionResult result = co_await execute_ddl(next.version->schema, tx.handle, keyspace, stmt);
        if (type_matches_tag<Failure>(result)) {
            co_await pager::abort(move(tx));
            co_return result;
        }
        // @note published before the commit: readers pin it only once its commit is durable, and the
        // next writer begins after this commit. A changed schema always writes pages, so the commit
        // takes next_commit_seq.
        if (next.version->schema.version != loaded) {
            publish(catalog.schemas, move(next), pager::next_commit_seq(tx));
        }
        co_await pager::commit(move(tx));
        co_return result;
    }

    coroutine::Task<ExecutionResult> execute(ShardStorage& shard, Catalog& catalog, const Statement& statement, String8 keyspace, RowSink sink) {
        co_return co_await visit(statement.value, [&shard, &catalog, keyspace, sink]<typename T>(const T& stmt) -> coroutine::Task<ExecutionResult> {
            constexpr StatementAccess access = access_of<T>();
            if constexpr (access == StatementAccess::Session) {
                SchemaPin schema = pin(catalog.schemas);
                co_return execute_use(schema.version->schema, stmt);
            } else if constexpr (access == StatementAccess::Read) {
                co_return co_await execute_read(shard, catalog, stmt, keyspace, sink);
            } else if constexpr (access == StatementAccess::Write) {
                co_return co_await execute_write(shard, catalog, stmt, keyspace);
            } else {
                co_return co_await execute_schema_change(shard, catalog, stmt, keyspace);
            }
        });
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
