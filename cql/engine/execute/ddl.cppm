module;
#include <coroutine>

export module cql.engine.execute.ddl;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

import cql.engine.result;
import cql.engine.schema;
import cql.engine.schema.store;
import cql.language.statements;

using namespace plexdb;

export namespace cql::engine {
    // Schema statements, inside the exclusive write transaction `tx`. Each validates against
    // `schema`, the newest version, writes the schema rows the statement changes and marks them
    // in `changes`. `current_keyspace` resolves unqualified names.
    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime time, String8 current_keyspace, schema::store::Changes& changes, const CreateKeyspace& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime time, String8 current_keyspace, schema::store::Changes& changes, const AlterKeyspace& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime time, String8 current_keyspace, schema::store::Changes& changes, const DropKeyspace& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime time, String8 current_keyspace, schema::store::Changes& changes, const CreateTable& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime time, String8 current_keyspace, schema::store::Changes& changes, const AlterTable& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime time, String8 current_keyspace, schema::store::Changes& changes, const DropTable& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime time, String8 current_keyspace, schema::store::Changes& changes, const TruncateTable& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime time, String8 current_keyspace, schema::store::Changes& changes, const CreateIndex& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime time, String8 current_keyspace, schema::store::Changes& changes, const DropIndex& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime time, String8 current_keyspace, schema::store::Changes& changes, const CreateType& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime time, String8 current_keyspace, schema::store::Changes& changes, const AlterType& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime time, String8 current_keyspace, schema::store::Changes& changes, const DropType& stmt);
}
