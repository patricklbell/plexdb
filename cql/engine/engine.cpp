module;
#include <coroutine>

module cql.engine;

import plexdb.os;
import plexdb.pager;
import plexdb.pager.types;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.engine.auth.authorize;
import cql.engine.auth.resource;
import cql.engine.auth.role_statements;
import cql.engine.auth.roles;
import cql.engine.execute.ddl;
import cql.engine.execute.describe;
import cql.engine.execute.evaluator;
import cql.engine.execute.name_resolution;
import cql.engine.execute.select;
import cql.engine.mutation;
import cql.engine.schema;
import cql.engine.schema.store;
import cql.language;
import cql.password;

namespace cql::engine {
    // @note every statement type is in exactly one list; an unlisted type does not compile
    enum class StatementAccess : U8 {
        Session,
        Read,
        Write,
        SchemaChange,
        RoleRead,
        RoleWrite,
    };

    using SessionStatements      = TypeList<UseKeyspace>;
    using ReadStatements         = TypeList<Select, Describe>;
    using WriteStatements        = TypeList<Insert, Update, Delete, Batch>;
    using SchemaChangeStatements = TypeList<
        CreateKeyspace, AlterKeyspace, DropKeyspace,
        CreateTable, AlterTable, DropTable, TruncateTable,
        CreateIndex, DropIndex,
        CreateType, AlterType, DropType>;
    using RoleReadStatements  = TypeList<ListRoles, ListPermissions>;
    using RoleWriteStatements = TypeList<CreateRole, AlterRole, DropRole, RoleGrant, PermissionGrant>;

    template<typename T>
    static constexpr StatementAccess access_of() {
        if constexpr (IsInTypeList<T, SessionStatements>) {
            return StatementAccess::Session;
        } else if constexpr (IsInTypeList<T, ReadStatements>) {
            return StatementAccess::Read;
        } else if constexpr (IsInTypeList<T, WriteStatements>) {
            return StatementAccess::Write;
        } else if constexpr (IsInTypeList<T, RoleReadStatements>) {
            return StatementAccess::RoleRead;
        } else if constexpr (IsInTypeList<T, RoleWriteStatements>) {
            return StatementAccess::RoleWrite;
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

    // a read transaction and the schema its snapshot sees
    struct ReadSnapshot {
        pager::ReadTx tx;
        SchemaPin     schema;
    };

    static coroutine::Task<ReadSnapshot> begin_read(Database& database) {
        pager::ReadTx tx = co_await pager::begin_read(*database.pager);
        prune(database.schemas, pager::oldest_snapshot(*database.pager));
        SchemaPin schema = pin_at(database.schemas, pager::read_snapshot(tx));
        co_return ReadSnapshot{.tx = move(tx), .schema = move(schema)};
    }

    static coroutine::Task<ExecutionResult> execute_read(
        Database& database, const auto& stmt, String8 keyspace, RowSink sink, PageRequest page
    ) {
        ReadSnapshot          snapshot = co_await begin_read(database);
        const schema::Schema& schema   = snapshot.schema.version->schema;
        if constexpr (SameAs<RemoveCVRef<decltype(stmt)>, Describe>) {
            co_return co_await execute_describe(database.node, schema, snapshot.tx.handle, stmt, keyspace, sink);
        } else {
            co_return co_await execute_select(
                database.node, database.traces, schema, snapshot.tx.handle, stmt, EvalContext{}, keyspace, sink, page
            );
        }
    }

    template<typename T>
    static coroutine::Task<ExecutionResult> execute_write(
        Database& database, const T& stmt, String8 keyspace, RowSink sink, RequestOptions options
    ) {
        // @note writers run one at a time and see every earlier commit, so they use the newest version
        pager::WriteTx tx     = co_await pager::begin_write(*database.pager);
        SchemaPin      schema = pin(database.schemas);
        // @note taken once the transaction begins, so server timestamps follow commit order
        WriteTime             time{.timestamp_us = options.timestamp_us ? *options.timestamp_us : next_timestamp(database.timestamp_clock), .now_ms = S64(os::unix_ms_now())};
        Optional<AutoString8> call_error;
        ExecutionResult       result = co_await execute_mutation(
            schema.version->schema, tx.handle, EvalContext{.call_error = &call_error}, time, keyspace, sink, stmt
        );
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

    // gives the role that created a keyspace or table every permission on it, and removes every
    // role's permissions on what was dropped
    static coroutine::Task<void> update_permissions(
        const schema::Schema& schema, pager::WriteHandle tx, Optional<String8> user, String8 session_keyspace,
        const auto& stmt
    ) {
        using T = Decay<decltype(stmt)>;
        if constexpr (SameAs<T, CreateKeyspace> || SameAs<T, CreateTable>) {
            if (user) {
                auth::Resource created;
                if constexpr (SameAs<T, CreateKeyspace>) {
                    created = auth::keyspace_resource(stmt.name);
                } else {
                    created = auth::table_resource(statement_keyspace(stmt.name.keyspace_name, session_keyspace), stmt.name.table_name);
                }
                co_await auth::write_permissions(schema, tx, *user, created, auth::applicable_permissions(created.kind));
            }
        } else if constexpr (SameAs<T, DropKeyspace>) {
            co_await auth::remove_permissions_within(schema, tx, auth::keyspace_resource(stmt.keyspace));
            co_await auth::remove_permissions_within(schema, tx, auth::keyspace_functions(stmt.keyspace));
        } else if constexpr (SameAs<T, DropTable>) {
            co_await auth::remove_permissions_within(
                schema, tx,
                auth::table_resource(statement_keyspace(stmt.table.keyspace_name, session_keyspace), stmt.table.table_name)
            );
        }
        co_return;
    }

    template<typename T>
    static coroutine::Task<ExecutionResult> execute_schema_change(
        Database& database, const T& stmt, String8 keyspace, RequestOptions options
    ) {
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
            co_await update_permissions(current.version->schema, tx.handle, options.user, keyspace, stmt);
            SchemaPin next = make_version(co_await schema::store::refresh(tx.handle, current.version->schema, changes));
            publish(database.schemas, move(next), pager::next_commit_seq(tx));
        }
        co_await pager::commit(move(tx));
        co_return result;
    }

    static coroutine::Task<ExecutionResult> execute_role_write(Database& database, const auto& stmt, String8 keyspace, String8 user) {
        pager::WriteTx  tx     = co_await pager::begin_write(*database.pager);
        SchemaPin       pinned = pin(database.schemas);
        const auto&     schema = pinned.version->schema;
        auth::Principal actor  = co_await auth::load_principal(schema, tx.handle, user);

        using T = RemoveCVRef<decltype(stmt)>;
        ExecutionResult result;
        if constexpr (SameAs<T, CreateRole>) {
            result = co_await auth::create_role(schema, tx.handle, actor, stmt);
        } else if constexpr (SameAs<T, AlterRole>) {
            result = co_await auth::alter_role(schema, tx.handle, actor, stmt);
        } else if constexpr (SameAs<T, DropRole>) {
            result = co_await auth::drop_role(schema, tx.handle, actor, stmt);
        } else if constexpr (SameAs<T, RoleGrant>) {
            result = co_await auth::grant_or_revoke_role(schema, tx.handle, actor, stmt);
        } else {
            static_assert(SameAs<T, PermissionGrant>, "unhandled role statement");
            result = co_await auth::grant_or_revoke_permissions(schema, tx.handle, actor, keyspace, stmt);
        }
        if (type_matches_tag<Failure>(result)) {
            co_await pager::abort(move(tx));
        } else {
            co_await pager::commit(move(tx));
        }
        co_return result;
    }

    static coroutine::Task<ExecutionResult> execute_role_read(
        Database& database, const auto& stmt, String8 keyspace, RowSink sink, String8 user
    ) {
        ReadSnapshot    snapshot = co_await begin_read(database);
        const auto&     schema   = snapshot.schema.version->schema;
        auth::Principal actor    = co_await auth::load_principal(schema, snapshot.tx.handle, user);

        using T = RemoveCVRef<decltype(stmt)>;
        if constexpr (SameAs<T, ListRoles>) {
            co_return co_await auth::list_roles(schema, snapshot.tx.handle, actor, sink, stmt);
        } else {
            static_assert(SameAs<T, ListPermissions>, "unhandled role statement");
            co_return co_await auth::list_permissions(schema, snapshot.tx.handle, actor, keyspace, sink, stmt);
        }
    }

    // @note checked in a transaction of its own: a permission revoked while the statement runs may
    // still let it through, as Cassandra's permission cache does
    static coroutine::Task<Optional<Failure>> authorize(Database& database, const Statement& statement, String8 keyspace, String8 user) {
        ReadSnapshot snapshot = co_await begin_read(database);
        co_return co_await auth::authorize(snapshot.schema.version->schema, snapshot.tx.handle, user, keyspace, statement);
    }

    coroutine::Task<ExecutionResult> execute(Database& database, const Statement& statement, String8 keyspace, RowSink sink, RequestOptions options) {
        if (options.user) {
            if (Optional<Failure> failure = co_await authorize(database, statement, keyspace, *options.user)) {
                co_return move(*failure);
            }
        }
        co_return co_await visit(statement.value, [&database, keyspace, sink, options]<typename T>(const T& stmt) -> coroutine::Task<ExecutionResult> {
            constexpr StatementAccess access = access_of<T>();
            if constexpr (access == StatementAccess::Session) {
                SchemaPin schema = pin_durable(database);
                co_return execute_use(schema.version->schema, stmt);
            } else if constexpr (access == StatementAccess::Read) {
                co_return co_await execute_read(database, stmt, keyspace, sink, options.page);
            } else if constexpr (access == StatementAccess::Write) {
                co_return co_await execute_write(database, stmt, keyspace, sink, options);
            } else if constexpr (access == StatementAccess::SchemaChange) {
                co_return co_await execute_schema_change(database, stmt, keyspace, options);
            } else {
                if (!options.user) {
                    co_return auth::unauthorized("You have to be logged in and not anonymous to perform this request"_as);
                }
                if constexpr (access == StatementAccess::RoleRead) {
                    co_return co_await execute_role_read(database, stmt, keyspace, sink, *options.user);
                } else {
                    co_return co_await execute_role_write(database, stmt, keyspace, *options.user);
                }
            }
        });
    }

    coroutine::Task<bool> authenticate(Database& database, String8 role, String8 password) {
        ReadSnapshot snapshot = co_await begin_read(database);
        co_return co_await auth::authenticate(snapshot.schema.version->schema, snapshot.tx.handle, role, password);
    }

    coroutine::Task<void> create_superuser_if_missing(Database& database, String8 role, String8 password) {
        pager::WriteTx tx     = co_await pager::begin_write(*database.pager);
        SchemaPin      schema = pin(database.schemas);
        if (co_await auth::read_role(schema.version->schema, tx.handle, role)) {
            co_await pager::abort(move(tx));
            co_return;
        }
        auth::Role superuser{.name = AutoString8(role), .can_login = true, .superuser = true, .member_of = {}, .salted_hash = password::hash(password)};
        co_await auth::write_role(schema.version->schema, tx.handle, superuser);
        co_await pager::commit(move(tx));
    }
}
