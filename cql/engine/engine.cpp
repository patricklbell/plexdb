module;
#include <coroutine>

module cql.engine;

import plexdb.thread_worker;
import plexdb.expected;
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
import cql.engine.mutation.using_parameters;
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

    // a read transaction and the state its snapshot sees
    struct ReadSnapshot {
        pager::ReadTx tx;
        SchemaPin     schema;
        RolesPin      roles;
    };

    static coroutine::Task<ReadSnapshot> begin_read(Database& database) {
        pager::ReadTx tx = co_await pager::begin_read(*database.pager);
        prune(database.schemas, pager::oldest_snapshot(*database.pager));
        prune(database.roles, pager::oldest_snapshot(*database.pager));
        SchemaPin schema = pin_at(database.schemas, pager::read_snapshot(tx));
        RolesPin  roles  = pin_at(database.roles, pager::read_snapshot(tx));
        co_return ReadSnapshot{.tx = move(tx), .schema = move(schema), .roles = move(roles)};
    }

    // a write transaction and the newest state
    // @note writers run one at a time and see every earlier commit, so theirs is the newest version
    struct WriteSnapshot {
        pager::WriteTx tx;
        SchemaPin      schema;
        RolesPin       roles;
    };

    static coroutine::Task<WriteSnapshot> begin_write(Database& database) {
        pager::WriteTx tx = co_await pager::begin_write(*database.pager);
        co_return WriteSnapshot{.tx = move(tx), .schema = pin(database.schemas), .roles = pin(database.roles)};
    }

    // @note `snapshot` is the one the statement runs in, so no REVOKE comes between the two
    static Optional<Failure> authorize(const auto& snapshot, const Statement& statement, String8 keyspace, Optional<String8> user) {
        if (!user) {
            return {};
        }
        return auth::authorize(snapshot.schema.version->value, snapshot.roles.version->value, *user, keyspace, statement);
    }

    // @note published before the commit: readers pin a version only once its commit is durable, and
    // the next writer begins after this commit. A change always writes pages, so the commit takes
    // next_commit_seq.
    static coroutine::Task<void> publish_roles(Database& database, const WriteSnapshot& snapshot, const auth::RoleChanges& changes) {
        if (changes.any) {
            auth::Principals next = co_await auth::load_principals(snapshot.schema.version->value, snapshot.tx.handle);
            publish(database.roles, move(next), pager::next_commit_seq(snapshot.tx));
        }
    }

    // the statement's plan, or the one in `replanned`, if made for `schema`, otherwise a new one there
    static Expected<const StatementPlan*, Failure> current_plan(
        const BoundStatement& bound, const schema::Schema& schema, String8 keyspace, Optional<StatementPlan>& replanned
    ) {
        if (bound.plan != nullptr && bound.plan->schema_version == schema.version) {
            return bound.plan;
        }
        if (replanned && replanned->schema_version == schema.version) {
            return &*replanned;
        }
        auto plan = plan_statement(schema, *bound.statement, keyspace);
        if (!plan) {
            return Unexpected<Failure>{move(plan.error())};
        }
        replanned = move(*plan);
        return &*replanned;
    }

    static coroutine::Task<ExecutionResult> execute_read(
        Database& database, BoundStatement bound, String8 keyspace, RowSink sink, RequestOptions options
    ) {
        ReadSnapshot snapshot = co_await begin_read(database);
        if (Optional<Failure> failure = authorize(snapshot, *bound.statement, keyspace, options.user)) {
            co_return move(*failure);
        }
        const schema::Schema& schema = snapshot.schema.version->value;
        if (type_matches_tag<Describe>(bound.statement->value)) {
            co_return co_await execute_describe(database.node, schema, snapshot.tx.handle, get<Describe>(bound.statement->value), keyspace, sink);
        }
        Optional<StatementPlan> replanned;
        auto                    plan = current_plan(bound, schema, keyspace, replanned);
        if (!plan) {
            co_return move(plan.error());
        }
        co_return co_await execute_select(
            database.node, database.traces, schema, snapshot.tx.handle, get<planner::SelectPlan>((*plan)->value),
            EvalContext{.values = bound.values}, sink, options.page
        );
    }

    // The writes of `statements`. Plans made on the way are kept in `replanned`, one per statement,
    // and used again while the schema stays the same.
    static Expected<DynamicArray<BatchedWrite>, Failure> plan_writes(
        const schema::Schema& schema, Optional<Batch::Kind> kind, TArrayView<const BoundStatement> statements, String8 keyspace,
        DynamicArray<Optional<StatementPlan>>& replanned
    ) {
        DynamicArray<BatchedWrite> writes;
        for (U64 i = 0; i < statements.length; i++) {
            const BoundStatement& bound = statements.ptr[i];
            auto                  plan  = current_plan(bound, schema, keyspace, replanned[i]);
            if (!plan) {
                return Unexpected<Failure>{move(plan.error())};
            }
            const auto& planned = (*plan)->value;
            if (type_matches_tag<WritePlan>(planned)) {
                push_back(writes, BatchedWrite{.plan = &get<WritePlan>(planned), .values = bound.values});
            } else if (!kind && type_matches_tag<DynamicArray<WritePlan>>(planned)) {
                for (const WritePlan& write : get<DynamicArray<WritePlan>>(planned)) {
                    push_back(writes, BatchedWrite{.plan = &write, .values = bound.values});
                }
            } else {
                return Unexpected<Failure>{invalid("BATCH children must be INSERT, UPDATE, or DELETE"_as)};
            }
        }
        return writes;
    }

    // Brings the pages the writes will look at into the cache, before the write transaction begins:
    // a page it has to read holds up every other writer.
    // @note a failure is left for the write transaction to report, which sees the newest state
    static coroutine::Task<void> preload_writes(
        Database& database, Optional<Batch::Kind> kind, TArrayView<const BoundStatement> statements, String8 keyspace,
        DynamicArray<Optional<StatementPlan>>& replanned
    ) {
        constexpr U64 MAX_CONCURRENT = 32;

        ReadSnapshot snapshot = co_await begin_read(database);
        auto         planned  = plan_writes(snapshot.schema.version->value, kind, statements, keyspace, replanned);
        if (!planned) {
            co_return;
        }
        auto preload = [tx = snapshot.tx.handle](const BatchedWrite& write) -> coroutine::Task<> {
            return preload_write(tx, *write.plan, EvalContext{.values = write.values});
        };
        for (U64 i = 0; i < planned->length; i += MAX_CONCURRENT) {
            TArrayView<const BatchedWrite> writes{planned->ptr + i, min(MAX_CONCURRENT, planned->length - i)};
            if (writes.length == 1) {
                co_await preload(writes.ptr[0]);
            } else {
                co_await coroutine::when_all(writes, preload);
            }
        }
    }

    // without `kind`, runs the only statement
    static coroutine::Task<ExecutionResult> run_writes(
        const schema::Schema& schema, pager::WriteHandle tx, Optional<Batch::Kind> kind,
        TArrayView<const BoundStatement> statements, String8 keyspace, DynamicArray<Optional<StatementPlan>>& replanned,
        EvalContext ctx, WriteTime time, RowSink sink
    ) {
        auto planned = plan_writes(schema, kind, statements, keyspace, replanned);
        if (!planned) {
            co_return move(planned.error());
        }
        const DynamicArray<BatchedWrite>& batched = *planned;
        if (kind) {
            const UsingParameters none;
            co_return co_await execute_batch(tx, *kind, none, batched, ctx, time, sink);
        }
        const BoundStatement& bound = statements.ptr[0];
        ctx.values                  = bound.values;
        if (type_matches_tag<Batch>(bound.statement->value)) {
            const Batch& batch = get<Batch>(bound.statement->value);
            co_return co_await execute_batch(tx, batch.kind, batch.using_parameters, batched, ctx, time, sink);
        }
        co_return co_await execute_write(tx, *batched[0].plan, ctx, time, sink);
    }

    static coroutine::Task<ExecutionResult> execute_writes(
        Database& database, Optional<Batch::Kind> kind, TArrayView<const BoundStatement> statements, String8 keyspace,
        RowSink sink, RequestOptions options
    ) {
        DynamicArray<Optional<StatementPlan>> replanned;
        resize(replanned, statements.length);
        co_await preload_writes(database, kind, statements, keyspace, replanned);
        WriteSnapshot snapshot = co_await begin_write(database);
        for (const BoundStatement& bound : statements) {
            if (Optional<Failure> failure = authorize(snapshot, *bound.statement, keyspace, options.user)) {
                co_await pager::abort(move(snapshot.tx));
                co_return move(*failure);
            }
        }
        // @note taken once the transaction begins, so server timestamps follow commit order
        WriteTime time{
            .timestamp_us = options.timestamp_us ? *options.timestamp_us : pager::next_timestamp(snapshot.tx),
            .now_ms       = S64(os::unix_ms_now()),
        };
        Optional<AutoString8> call_error;
        ExecutionResult       result = co_await run_writes(
            snapshot.schema.version->value, snapshot.tx.handle, kind, statements, keyspace, replanned,
            EvalContext{.call_error = &call_error}, time, sink
        );
        if (call_error && !type_matches_tag<Failure>(result)) {
            result = Failure{.kind = FailureKind::Invalid, .message = move(*call_error)};
        }
        if (type_matches_tag<Failure>(result)) {
            co_await pager::abort(move(snapshot.tx));
        } else {
            co_await pager::commit(move(snapshot.tx));
        }
        co_return result;
    }

    // gives the role that created a keyspace or table every permission on it, and removes every
    // role's permissions on what was dropped
    static coroutine::Task<void> update_permissions(
        const schema::Schema& schema, pager::WriteHandle tx, auth::RoleChanges& changes, Optional<String8> user,
        String8 session_keyspace, const auto& stmt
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
                co_await auth::write_permissions(schema, tx, changes, *user, created, auth::applicable_permissions(created.kind));
            }
        } else if constexpr (SameAs<T, DropKeyspace>) {
            co_await auth::remove_permissions_within(schema, tx, changes, auth::keyspace_resource(stmt.keyspace));
            co_await auth::remove_permissions_within(schema, tx, changes, auth::keyspace_functions(stmt.keyspace));
        } else if constexpr (SameAs<T, DropTable>) {
            co_await auth::remove_permissions_within(
                schema, tx, changes,
                auth::table_resource(statement_keyspace(stmt.table.keyspace_name, session_keyspace), stmt.table.table_name)
            );
        }
        co_return;
    }

    template<typename T>
    static coroutine::Task<ExecutionResult> execute_schema_change(
        Database& database, const Statement& statement, String8 keyspace, RequestOptions options
    ) {
        WriteSnapshot snapshot = co_await begin_write(database);
        if (Optional<Failure> failure = authorize(snapshot, statement, keyspace, options.user)) {
            co_await pager::abort(move(snapshot.tx));
            co_return move(*failure);
        }
        const T&               stmt    = get<T>(statement.value);
        const schema::Schema&  current = snapshot.schema.version->value;
        pager::WriteHandle     tx      = snapshot.tx.handle;
        schema::store::Changes changes;
        WriteTime              time{.timestamp_us = pager::next_timestamp(snapshot.tx), .now_ms = S64(os::unix_ms_now())};
        ExecutionResult        result = co_await execute_ddl(current, tx, time, keyspace, changes, stmt);
        if (type_matches_tag<Failure>(result)) {
            co_await pager::abort(move(snapshot.tx));
            co_return result;
        }
        if (schema::store::any(changes)) {
            auth::RoleChanges role_changes;
            co_await update_permissions(current, tx, role_changes, options.user, keyspace, stmt);
            co_await publish_roles(database, snapshot, role_changes);
            publish_schema(database.schemas, co_await schema::store::refresh(tx, current, changes), pager::next_commit_seq(snapshot.tx));
        }
        co_await pager::commit(move(snapshot.tx));
        co_return result;
    }

    template<typename T>
    static coroutine::Task<ExecutionResult> execute_role_write(
        Database& database, const Statement& statement, String8 keyspace, String8 user
    ) {
        const T&              stmt = get<T>(statement.value);
        Optional<AutoString8> salted_hash;
        if constexpr (SameAs<T, CreateRole> || SameAs<T, AlterRole>) {
            if (Optional<AutoString8> password = auth::plain_password(stmt.options)) {
                // @note before the transaction begins, which holds up other writers
                salted_hash = co_await thread_worker::run_on(*database.worker, [password = move(*password)] {
                    return password::hash(password);
                });
            }
        }
        WriteSnapshot           snapshot   = co_await begin_write(database);
        const schema::Schema&   schema     = snapshot.schema.version->value;
        const auth::Principals& principals = snapshot.roles.version->value;
        const auth::Principal   actor      = auth::principal_named(principals, user);
        pager::WriteHandle      tx         = snapshot.tx.handle;
        auth::RoleChanges       changes;
        ExecutionResult         result;
        if constexpr (SameAs<T, CreateRole>) {
            result = co_await auth::create_role(schema, tx, changes, actor, stmt, move(salted_hash));
        } else if constexpr (SameAs<T, AlterRole>) {
            result = co_await auth::alter_role(schema, tx, changes, actor, stmt, move(salted_hash));
        } else if constexpr (SameAs<T, DropRole>) {
            result = co_await auth::drop_role(schema, tx, changes, actor, stmt);
        } else if constexpr (SameAs<T, RoleGrant>) {
            result = co_await auth::grant_or_revoke_role(schema, tx, changes, principals, actor, stmt);
        } else {
            static_assert(SameAs<T, PermissionGrant>, "unhandled role statement");
            result = co_await auth::grant_or_revoke_permissions(schema, tx, changes, actor, keyspace, stmt);
        }
        if (type_matches_tag<Failure>(result)) {
            co_await pager::abort(move(snapshot.tx));
            co_return result;
        }
        co_await publish_roles(database, snapshot, changes);
        co_await pager::commit(move(snapshot.tx));
        co_return result;
    }

    template<typename T>
    static coroutine::Task<ExecutionResult> execute_role_read(
        Database& database, const Statement& statement, String8 keyspace, RowSink sink, String8 user
    ) {
        ReadSnapshot            snapshot   = co_await begin_read(database);
        const T&                stmt       = get<T>(statement.value);
        const schema::Schema&   schema     = snapshot.schema.version->value;
        const auth::Principals& principals = snapshot.roles.version->value;
        const auth::Principal   actor      = auth::principal_named(principals, user);
        if constexpr (SameAs<T, ListRoles>) {
            co_return co_await auth::list_roles(schema, snapshot.tx.handle, principals, actor, sink, stmt);
        } else {
            static_assert(SameAs<T, ListPermissions>, "unhandled role statement");
            co_return co_await auth::list_permissions(schema, snapshot.tx.handle, principals, actor, keyspace, sink, stmt);
        }
    }

    coroutine::Task<ExecutionResult> execute_batch(
        Database& database, Batch::Kind kind, DynamicArray<BoundStatement> statements, String8 keyspace, RowSink sink, RequestOptions options
    ) {
        co_return co_await execute_writes(database, kind, {statements.ptr, statements.length}, keyspace, sink, options);
    }

    coroutine::Task<ExecutionResult> execute(Database& database, BoundStatement bound, String8 keyspace, RowSink sink, RequestOptions options) {
        const Statement& statement = *bound.statement;
        co_return co_await visit(statement.value, [&database, &bound, &statement, keyspace, sink, options]<typename T>(const T& stmt) -> coroutine::Task<ExecutionResult> {
            constexpr StatementAccess access = access_of<T>();
            if constexpr (access == StatementAccess::Session) {
                SchemaPin schema = pin_durable(database);
                co_return execute_use(schema.version->value, stmt);
            } else if constexpr (access == StatementAccess::Read) {
                co_return co_await execute_read(database, bound, keyspace, sink, options);
            } else if constexpr (access == StatementAccess::Write) {
                co_return co_await execute_writes(database, {}, {&bound, 1}, keyspace, sink, options);
            } else if constexpr (access == StatementAccess::SchemaChange) {
                co_return co_await execute_schema_change<T>(database, statement, keyspace, options);
            } else {
                if (!options.user) {
                    co_return auth::unauthorized("You have to be logged in and not anonymous to perform this request"_as);
                }
                if constexpr (access == StatementAccess::RoleRead) {
                    co_return co_await execute_role_read<T>(database, statement, keyspace, sink, *options.user);
                } else {
                    co_return co_await execute_role_write<T>(database, statement, keyspace, *options.user);
                }
            }
        });
    }

    static coroutine::Task<Optional<auth::Role>> read_stored_role(Database& database, String8 name) {
        ReadSnapshot snapshot = co_await begin_read(database);
        co_return co_await auth::read_role(snapshot.schema.version->value, snapshot.tx.handle, name);
    }

    coroutine::Task<bool> authenticate(Database& database, String8 role, String8 password) {
        const Optional<auth::Role> stored = co_await read_stored_role(database, role);
        Optional<AutoString8>      salted_hash;
        if (stored && stored->can_login) {
            salted_hash = stored->salted_hash;
        }
        co_return co_await thread_worker::run_on(*database.worker, [password = AutoString8(password), salted_hash = move(salted_hash)] {
            if (!salted_hash) {
                password::verify_nothing(password);
                return false;
            }
            return password::verify(password, *salted_hash);
        });
    }

    coroutine::Task<void> create_superuser_if_missing(Database& database, String8 role, String8 password) {
        WriteSnapshot snapshot = co_await begin_write(database);
        if (find(snapshot.roles.version->value, AutoString8(role)) != nullptr) {
            co_await pager::abort(move(snapshot.tx));
            co_return;
        }
        auth::Role superuser{
            .name        = AutoString8(role),
            .can_login   = true,
            .superuser   = true,
            .member_of   = {},
            .salted_hash = password::hash(password),
        };
        auth::RoleChanges changes;
        co_await auth::write_role(snapshot.schema.version->value, snapshot.tx.handle, changes, superuser);
        co_await publish_roles(database, snapshot, changes);
        co_await pager::commit(move(snapshot.tx));
    }
}
