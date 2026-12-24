module;
#include <coroutine>

module cql.engine.tracing;

import plexdb.base;
import plexdb.coroutine;
import plexdb.dynamic.containers;
import plexdb.pager;

import cql.column_types;
import cql.engine.database;
import cql.engine.schema;
import cql.engine.schema.builtin;
import cql.engine.schema.store;
import cql.engine.storage.row_store;

namespace cql::engine {
    using column_types::ColumnValue;
    using column_types::NestedColumnValue;

    static column_types::Inet source_address(const LocalNode& node) {
        column_types::Inet out;
        out.v4 = node.address.octets;
        return out;
    }

    static coroutine::Task<void> write_session(
        const schema::Schema& schema, pager::WriteHandle tx, const LocalNode& node, const TraceSession& trace
    ) {
        using S = schema::builtin::system_traces::sessions;
        DynamicMap<NestedColumnValue, NestedColumnValue> parameters;
        for (const auto& p : trace.parameters) {
            insert(parameters, NestedColumnValue{ColumnValue{AutoString8(p.first)}}, NestedColumnValue{ColumnValue{AutoString8(p.second)}});
        }
        const schema::Table& tbl = schema::store::builtin_table(schema, S::TABLE);
        row_store::Row       row = row_store::empty_row(tbl);
        row[S::session_id]       = ColumnValue{trace.id};
        row[S::client]           = ColumnValue{source_address(node)};
        row[S::command]          = ColumnValue{"QUERY"_as};
        row[S::coordinator]      = ColumnValue{source_address(node)};
        row[S::coordinator_port] = ColumnValue{S32(node.native_port)};
        row[S::duration]         = ColumnValue{trace.duration_us};
        row[S::parameters]       = ColumnValue{move(parameters)};
        row[S::request]          = ColumnValue{AutoString8(trace.request)};
        row[S::started_at]       = ColumnValue{trace.started_at_ms};
        co_await row_store::put_row(tx, tbl, row);
    }

    static coroutine::Task<void> write_event(
        const schema::Schema& schema, pager::WriteHandle tx, const LocalNode& node, const column_types::UUID& session,
        const TraceEvent& event
    ) {
        using E                  = schema::builtin::system_traces::events;
        const schema::Table& tbl = schema::store::builtin_table(schema, E::TABLE);
        row_store::Row       row = row_store::empty_row(tbl);
        row[E::session_id]       = ColumnValue{session};
        row[E::event_id]         = ColumnValue{event.id};
        row[E::activity]         = ColumnValue{AutoString8(event.activity)};
        row[E::source]           = ColumnValue{source_address(node)};
        row[E::source_elapsed]   = ColumnValue{event.elapsed_us};
        row[E::source_port]      = ColumnValue{S32(node.native_port)};
        row[E::thread]           = ColumnValue{"native"_as};
        co_await row_store::put_row(tx, tbl, row);
    }

    coroutine::Task<void> record_trace(Database& database, const TraceSession& trace) {
        pager::WriteTx tx     = co_await pager::begin_write(*database.pager);
        SchemaPin      schema = pin(database.schemas);
        co_await write_session(schema.version->schema, tx.handle, database.node, trace);
        for (const TraceEvent& event : trace.events) {
            co_await write_event(schema.version->schema, tx.handle, database.node, trace.id, event);
        }
        co_await pager::commit(move(tx));
    }
}
