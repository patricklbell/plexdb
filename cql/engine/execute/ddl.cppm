module;
#include <coroutine>

export module cql.engine.execute.ddl;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

import cql.engine.result;
import cql.engine.schema;
import cql.engine.language.statements;

using namespace plexdb;

export namespace cql::engine {
    // Schema statements, inside the exclusive write transaction `tx`. `schema` is the next
    // version, published once `tx` commits. `current_keyspace` resolves unqualified names.
    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::WriteHandle tx, String8 current_keyspace, const CreateKeyspace& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::WriteHandle tx, String8 current_keyspace, const AlterKeyspace& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::WriteHandle tx, String8 current_keyspace, const DropKeyspace& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::WriteHandle tx, String8 current_keyspace, const CreateTable& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::WriteHandle tx, String8 current_keyspace, const AlterTable& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::WriteHandle tx, String8 current_keyspace, const DropTable& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::WriteHandle tx, String8 current_keyspace, const TruncateTable& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::WriteHandle tx, String8 current_keyspace, const CreateIndex& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::WriteHandle tx, String8 current_keyspace, const DropIndex& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::WriteHandle tx, String8 current_keyspace, const CreateType& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::WriteHandle tx, String8 current_keyspace, const AlterType& stmt);
    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::WriteHandle tx, String8 current_keyspace, const DropType& stmt);
}
