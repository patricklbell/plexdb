module cql.engine.execute.generated_tables;

import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.column_types;
import cql.language.column_value;
import cql.engine.schema.builtin;
import cql.engine.schema.store;

using namespace cql::column_types;

namespace cql::engine {
    namespace spec = schema::builtin;

    using Row = row_store::Row;

    static ColumnValue address_of(const LocalNode& node) {
        Inet address;
        address.v4 = node.address.octets;
        return ColumnValue{move(address)};
    }

    static Row local_row(const LocalNode& node, const schema::Schema& schema, const schema::Table& tbl) {
        using L = spec::system::local;
        Row row = row_store::empty_row(tbl);

        row[L::key]                     = text_value("local");
        row[L::bootstrapped]            = text_value("COMPLETED");
        row[L::broadcast_address]       = address_of(node);
        row[L::broadcast_port]          = ColumnValue{S32(node.native_port)};
        row[L::cluster_name]            = text_value(CLUSTER_NAME);
        row[L::cql_version]             = text_value("3.4.7");
        row[L::data_center]             = text_value("datacenter1");
        row[L::host_id]                 = ColumnValue{UUID{{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}}};
        row[L::listen_address]          = address_of(node);
        row[L::listen_port]             = ColumnValue{S32(node.native_port)};
        row[L::native_protocol_version] = text_value("5");
        row[L::partitioner]             = text_value("org.apache.cassandra.dht.Murmur3Partitioner");
        row[L::rack]                    = text_value("rack1");
        // @note must be consistent with the advertised protocol (v5) and CQL (3.4.7) versions:
        // drivers ignore a host offering v5 that reports a release before 4.0
        row[L::release_version] = text_value("5.0.8");
        row[L::rpc_address]     = address_of(node);
        row[L::rpc_port]        = ColumnValue{S32(node.native_port)};
        row[L::schema_version]  = ColumnValue{schema.digest};
        DynamicTaggedSet<NestedColumnValue> tokens{};
        insert(tokens, NestedColumnValue{text_value(NODE_TOKEN)});
        row[L::tokens]     = ColumnValue{move(tokens)};
        row[L::extensions] = ColumnValue{DynamicTaggedMap<NestedColumnValue, NestedColumnValue>{}};
        return row;
    }

    static void settings_rows(const LocalNode& node, const schema::Table& tbl, DynamicArray<Row>& out) {
        using S                                     = spec::system_views::settings;
        const Pair<String8, AutoString8> settings[] = {
            {                           "cluster_name",                                  AutoString8(CLUSTER_NAME)},
            {                            "partitioner", AutoString8("org.apache.cassandra.dht.Murmur3Partitioner")},
            {                  "native_transport_port",                              to_str(U64(node.native_port))},
            {         "user_defined_functions_enabled",                                       AutoString8("false")},
            {"scripted_user_defined_functions_enabled",                                       AutoString8("false")},
            {             "materialized_views_enabled",                                       AutoString8("false")},
        };
        for (const auto& [name, value] : settings) {
            Row row       = row_store::empty_row(tbl);
            row[S::name]  = text_value(name);
            row[S::value] = text_value(value);
            push_back(out, move(row));
        }
    }

    // The virtual keyspaces, and their tables, as system_virtual_schema lists them.
    static void virtual_schema_rows(const schema::Schema& schema, const schema::Table& tbl, DynamicArray<Row>& out) {
        namespace vs = spec::system_virtual_schema;
        for (const schema::Keyspace& ks : schema.keyspaces) {
            if (!ks.is_virtual) {
                continue;
            }
            if (tbl.builtin == vs::keyspaces::TABLE) {
                Row row                           = row_store::empty_row(tbl);
                row[vs::keyspaces::keyspace_name] = text_value(ks.name);
                push_back(out, move(row));
                continue;
            }
            for (const schema::Table& t : ks.tbls) {
                if (tbl.builtin == vs::tables::TABLE) {
                    Row row                        = row_store::empty_row(tbl);
                    row[vs::tables::keyspace_name] = text_value(ks.name);
                    row[vs::tables::table_name]    = text_value(t.name);
                    row[vs::tables::comment]       = text_value("");
                    push_back(out, move(row));
                    continue;
                }
                for (const schema::Column& col : t.cols) {
                    if (!col.dropped) {
                        push_back(out, schema::store::describe_column(tbl, ks.name, t.name, col));
                    }
                }
            }
        }
    }

    static void trace_session_rows(const LocalNode& node, const RecentTraces& traces, const schema::Table& tbl, DynamicArray<Row>& out) {
        using S = spec::system_traces::sessions;
        for (const TraceSession& session : traces.sessions) {
            DynamicTaggedMap<NestedColumnValue, NestedColumnValue> parameters;
            for (const auto& [name, value] : session.parameters) {
                insert(parameters, NestedColumnValue{text_value(name)}, NestedColumnValue{text_value(value)});
            }
            Row row                  = row_store::empty_row(tbl);
            row[S::session_id]       = ColumnValue{session.id};
            row[S::client]           = address_of(node);
            row[S::command]          = text_value("QUERY");
            row[S::coordinator]      = address_of(node);
            row[S::coordinator_port] = ColumnValue{S32(node.native_port)};
            row[S::duration]         = ColumnValue{session.duration_us};
            row[S::parameters]       = ColumnValue{move(parameters)};
            row[S::request]          = text_value(session.request);
            row[S::started_at]       = ColumnValue{session.started_at_ms};
            push_back(out, move(row));
        }
    }

    static void trace_event_rows(const LocalNode& node, const RecentTraces& traces, const schema::Table& tbl, DynamicArray<Row>& out) {
        using E = spec::system_traces::events;
        for (const TraceSession& session : traces.sessions) {
            for (const TraceEvent& event : session.events) {
                Row row                = row_store::empty_row(tbl);
                row[E::session_id]     = ColumnValue{session.id};
                row[E::event_id]       = ColumnValue{event.id};
                row[E::activity]       = text_value(event.activity);
                row[E::source]         = address_of(node);
                row[E::source_elapsed] = ColumnValue{event.elapsed_us};
                row[E::source_port]    = ColumnValue{S32(node.native_port)};
                row[E::thread]         = text_value("native");
                push_back(out, move(row));
            }
        }
    }

    DynamicArray<Row> generate_rows(const LocalNode& node, const RecentTraces& traces, const schema::Schema& schema, const schema::Table& tbl) {
        DynamicArray<Row> rows;
        switch (tbl.builtin) {
            case spec::system::local::TABLE:
                push_back(rows, local_row(node, schema, tbl));
                break;
            case spec::system_views::settings::TABLE:
                settings_rows(node, tbl, rows);
                break;
            case spec::system_virtual_schema::keyspaces::TABLE:
            case spec::system_virtual_schema::tables::TABLE:
            case spec::system_virtual_schema::columns::TABLE:
                virtual_schema_rows(schema, tbl, rows);
                break;
            case spec::system_traces::sessions::TABLE:
                trace_session_rows(node, traces, tbl, rows);
                break;
            case spec::system_traces::events::TABLE:
                trace_event_rows(node, traces, tbl, rows);
                break;
            default:
                assert_true(false, "a generated table has no generator");
        }
        return rows;
    }
}
