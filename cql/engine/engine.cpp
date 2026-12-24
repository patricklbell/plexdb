module;
#include <coroutine>

module cql.engine;

import plexdb.os;
import plexdb.pager;
import plexdb.pager.types;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.engine.execute.auth;
import cql.engine.execute.ddl;
import cql.engine.schema;
import cql.language;
import cql.engine.execute.evaluator;
import cql.engine.execute.functions;
import cql.engine.execute.mutation;
import cql.engine.execute.select;
import cql.engine.schema.store;
import cql.engine.schema.builtin;
import cql.engine.storage.row_store;
import cql.column_types;

namespace cql::engine {
    // @note every statement type is in exactly one list; an unlisted type does not compile
    enum class StatementAccess : U8 {
        Session,
        Read,
        Write,
        SchemaChange,
        Roles,
    };

    using SessionStatements      = TypeList<UseKeyspace>;
    using ReadStatements         = TypeList<Select>;
    using WriteStatements        = TypeList<Insert, Update, Delete, Batch>;
    using SchemaChangeStatements = TypeList<
        CreateKeyspace, AlterKeyspace, DropKeyspace,
        CreateTable, AlterTable, DropTable, TruncateTable,
        CreateIndex, DropIndex,
        CreateType, AlterType, DropType>;
    using RoleStatements = TypeList<CreateRole, AlterRole, DropRole, RoleGrant, PermissionGrant, ListRoles, ListPermissions>;

    template<typename T>
    static constexpr StatementAccess access_of() {
        if constexpr (IsInTypeList<T, SessionStatements>) {
            return StatementAccess::Session;
        } else if constexpr (IsInTypeList<T, ReadStatements>) {
            return StatementAccess::Read;
        } else if constexpr (IsInTypeList<T, WriteStatements>) {
            return StatementAccess::Write;
        } else if constexpr (IsInTypeList<T, RoleStatements>) {
            return StatementAccess::Roles;
        } else {
            static_assert(IsInTypeList<T, SchemaChangeStatements>, "statement type has no access class");
            return StatementAccess::SchemaChange;
        }
    }

    static ExecutionResult execute_use(const schema::Schema& schema, const UseKeyspace& stmt) {
        if (schema::read_keyspace(schema, stmt.keyspace).value == nullptr) {
            return keyspace_not_found(stmt.keyspace);
        }
        return KeyspaceSet{.keyspace = AutoString8(stmt.keyspace)};
    }

    static coroutine::Task<ExecutionResult> execute_read(Database& database, const Select& stmt, String8 keyspace, RowSink sink, PageRequest page) {
        pager::ReadTx tx = co_await pager::begin_read(*database.pager);
        prune(database.schemas, pager::oldest_snapshot(*database.pager));
        SchemaPin schema = pin_at(database.schemas, pager::read_snapshot(tx));
        co_return co_await execute_select(database.node, schema.version->schema, tx.handle, stmt, EvalContext{}, keyspace, sink, page);
    }

    template<typename T>
    static coroutine::Task<ExecutionResult> execute_write(Database& database, const T& stmt, String8 keyspace, RowSink sink, RequestOptions options) {
        // @note writers run one at a time and see every earlier commit, so they use the newest version
        pager::WriteTx tx     = co_await pager::begin_write(*database.pager);
        SchemaPin      schema = pin(database.schemas);
        // @note taken once the transaction begins, so server timestamps follow commit order
        WriteTime             time{.timestamp_us = options.timestamp_us ? *options.timestamp_us : next_timestamp(database.timestamp_clock), .now_ms = S64(os::unix_ms_now())};
        Optional<AutoString8> call_error;
        ExecutionResult       result = co_await execute_mutation(schema.version->schema, tx.handle, EvalContext{.call_error = &call_error}, time, keyspace, sink, stmt);
        if (call_error && !type_matches_tag<Failure>(result)) {
            result = Failure{.kind = FailureKind::Invalid, .message = move(*call_error)};
        }
        if (type_matches_tag<Failure>(result)) {
            co_await pager::abort(move(tx));
        } else {
            co_await pager::commit(move(tx));
        }
        co_return result;
    }

    template<typename T>
    static coroutine::Task<ExecutionResult> execute_schema_change(Database& database, const Statement& statement, const T& stmt, String8 keyspace, RequestOptions options) {
        pager::WriteTx         tx      = co_await pager::begin_write(*database.pager);
        SchemaPin              current = pin(database.schemas);
        schema::store::Changes changes;
        WriteTime              time{.timestamp_us = next_timestamp(database.timestamp_clock), .now_ms = S64(os::unix_ms_now())};
        ExecutionResult        result = co_await execute_ddl(current.version->schema, tx.handle, time, keyspace, changes, stmt);
        if (type_matches_tag<Failure>(result)) {
            co_await pager::abort(move(tx));
            co_return result;
        }
        // @note published before the commit: readers pin it only once its commit is durable, and the
        // next writer begins after this commit. A changed schema always writes pages, so the commit
        // takes next_commit_seq.
        if (schema::store::any(changes)) {
            co_await auth::update_permissions(current.version->schema, tx.handle, options.user, keyspace, statement);
            SchemaPin next = make_version(co_await schema::store::refresh(tx.handle, current.version->schema, changes));
            publish(database.schemas, move(next), pager::next_commit_seq(tx));
        }
        co_await pager::commit(move(tx));
        co_return result;
    }

    static coroutine::Task<ExecutionResult> execute_role_statement(Database& database, const Statement& statement, String8 keyspace, RowSink sink, RequestOptions options) {
        pager::WriteTx  tx     = co_await pager::begin_write(*database.pager);
        SchemaPin       schema = pin(database.schemas);
        ExecutionResult result = co_await auth::execute_role_statement(schema.version->schema, tx.handle, options.user, keyspace, sink, statement);
        if (type_matches_tag<Failure>(result)) {
            co_await pager::abort(move(tx));
        } else {
            co_await pager::commit(move(tx));
        }
        co_return result;
    }

    // @note checked in a transaction of its own: a permission revoked while the statement runs may
    // still let it through, as Cassandra's permission cache does
    static coroutine::Task<Optional<Failure>> authorize(Database& database, const Statement& statement, String8 keyspace, String8 user) {
        pager::ReadTx tx = co_await pager::begin_read(*database.pager);
        prune(database.schemas, pager::oldest_snapshot(*database.pager));
        SchemaPin schema = pin_at(database.schemas, pager::read_snapshot(tx));
        co_return co_await auth::authorize(schema.version->schema, tx.handle, user, keyspace, statement);
    }

    coroutine::Task<ExecutionResult> execute(Database& database, const Statement& statement, String8 keyspace, RowSink sink, RequestOptions options) {
        if (options.user) {
            if (Optional<Failure> failure = co_await authorize(database, statement, keyspace, *options.user)) {
                co_return move(*failure);
            }
        }
        co_return co_await visit(statement.value, [&database, &statement, keyspace, sink, options]<typename T>(const T& stmt) -> coroutine::Task<ExecutionResult> {
            constexpr StatementAccess access = access_of<T>();
            if constexpr (access == StatementAccess::Session) {
                SchemaPin schema = pin_durable(database);
                co_return execute_use(schema.version->schema, stmt);
            } else if constexpr (access == StatementAccess::Read) {
                co_return co_await execute_read(database, stmt, keyspace, sink, options.page);
            } else if constexpr (access == StatementAccess::Write) {
                co_return co_await execute_write(database, stmt, keyspace, sink, options);
            } else if constexpr (access == StatementAccess::Roles) {
                co_return co_await execute_role_statement(database, statement, keyspace, sink, options);
            } else {
                co_return co_await execute_schema_change(database, statement, stmt, keyspace, options);
            }
        });
    }

    coroutine::Task<void> record_trace(Database& database, const TraceSession& trace) {
        using S = schema::builtin::system_traces::sessions;
        using column_types::ColumnValue;
        using column_types::NestedColumnValue;

        pager::WriteTx       tx     = co_await pager::begin_write(*database.pager);
        SchemaPin            schema = pin(database.schemas);
        const schema::Table& tbl    = schema::store::builtin_table(schema.version->schema, S::TABLE);
        row_store::Row       row    = row_store::empty_row(tbl);
        column_types::Inet   coordinator;
        coordinator.v4 = database.node.address.octets;
        DynamicMap<NestedColumnValue, NestedColumnValue> parameters;
        for (const auto& p : trace.parameters) {
            insert(parameters, NestedColumnValue{ColumnValue{AutoString8(p.first)}}, NestedColumnValue{ColumnValue{AutoString8(p.second)}});
        }
        row[S::session_id]       = ColumnValue{trace.id};
        row[S::client]           = ColumnValue{coordinator};
        row[S::command]          = ColumnValue{AutoString8("QUERY")};
        row[S::coordinator]      = ColumnValue{move(coordinator)};
        row[S::coordinator_port] = ColumnValue{S32(database.node.native_port)};
        row[S::duration]         = ColumnValue{trace.duration_us};
        row[S::parameters]       = ColumnValue{move(parameters)};
        row[S::request]          = ColumnValue{AutoString8(trace.request)};
        row[S::started_at]       = ColumnValue{trace.started_at_ms};
        co_await row_store::put_row(tx.handle, tbl, row);

        using E                    = schema::builtin::system_traces::events;
        const schema::Table& table = schema::store::builtin_table(schema.version->schema, E::TABLE);
        for (const TraceEvent& event : trace.events) {
            row_store::Row     e = row_store::empty_row(table);
            column_types::Inet source;
            source.v4            = database.node.address.octets;
            e[E::session_id]     = ColumnValue{trace.id};
            e[E::event_id]       = ColumnValue{event.id};
            e[E::activity]       = ColumnValue{AutoString8(event.activity)};
            e[E::source]         = ColumnValue{move(source)};
            e[E::source_elapsed] = ColumnValue{event.elapsed_us};
            e[E::source_port]    = ColumnValue{S32(database.node.native_port)};
            e[E::thread]         = ColumnValue{AutoString8("native")};
            co_await row_store::put_row(tx.handle, table, e);
        }
        co_await pager::commit(move(tx));
    }

    coroutine::Task<bool> authenticate(Database& database, String8 role, String8 password) {
        pager::ReadTx tx = co_await pager::begin_read(*database.pager);
        prune(database.schemas, pager::oldest_snapshot(*database.pager));
        SchemaPin schema = pin_at(database.schemas, pager::read_snapshot(tx));
        co_return co_await auth::authenticate(schema.version->schema, tx.handle, role, password);
    }

    coroutine::Task<void> create_superuser_if_missing(Database& database, String8 role, String8 password) {
        pager::WriteTx tx     = co_await pager::begin_write(*database.pager);
        SchemaPin      schema = pin(database.schemas);
        if (co_await auth::create_superuser_if_missing(schema.version->schema, tx.handle, role, password)) {
            co_await pager::commit(move(tx));
        } else {
            co_await pager::abort(move(tx));
        }
    }

    column_types::UUID new_timeuuid() {
        return functions::now_timeuuid();
    }
}
