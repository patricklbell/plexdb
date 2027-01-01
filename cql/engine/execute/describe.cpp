module;
#include <coroutine>

module cql.engine.execute.describe;

import plexdb.dynamic.containers;
import plexdb.os;
import plexdb.sort;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.column_types;
import cql.engine.execute.value_text;
import cql.engine.schema.builtin;
import cql.engine.schema.store;
import cql.engine.storage.row_store;
import cql.language.types;

using namespace cql::column_types;

namespace cql::engine {
    namespace ss = schema::builtin::system_schema;

    using Map = DynamicTaggedMap<NestedColumnValue, NestedColumnValue>;

    // ========================================================================
    // names
    // ========================================================================
    static AutoString8 qualified(String8 keyspace, String8 name) {
        return quote_identifier(keyspace) + "." + quote_identifier(name);
    }

    static AutoString8 quoted_text(String8 text) {
        AutoString8 out("'");
        for (U64 i = 0; i < text.length; i++) {
            char c = text.data[i];
            out += c == '\'' ? String8("''") : String8(&c, 1);
        }
        return out + "'";
    }

    // Cassandra lists elements by name, ignoring case
    static bool name_before(String8 a, String8 b) {
        AutoString8 lower_a(a);
        AutoString8 lower_b(b);
        to_lowercase_inplace(lower_a);
        to_lowercase_inplace(lower_b);
        return lower_a == lower_b ? AutoString8(a) < AutoString8(b) : lower_a < lower_b;
    }

    template<typename T>
    static DynamicArray<const T*> by_name(const auto& elements) {
        DynamicArray<const T*> out;
        for (const T& element : elements) {
            push_back(out, &element);
        }
        sort::sort(TArrayView(out.ptr, out.length), [](const T* a, const T* b) { return name_before(a->name, b->name); });
        return out;
    }

    // ========================================================================
    // create statements
    // ========================================================================
    static AutoString8 map_text(const ColumnValue& value, String8 class_package) {
        if (!type_matches_tag<Map>(value)) {
            return "{}"_as;
        }
        struct Entry {
            AutoString8 key;
            AutoString8 value;
        };
        DynamicArray<Entry> entries;
        for (const auto& entry : get<Map>(value)) {
            push_back(entries, Entry{.key = get<AutoString8>(entry.first.value), .value = get<AutoString8>(entry.second.value)});
        }
        sort::sort(TArrayView(entries.ptr, entries.length), [](const Entry& a, const Entry& b) { return a.key < b.key; });
        AutoString8 out("{");
        for (const Entry& entry : entries) {
            String8 text      = entry.value;
            bool    shortened = entry.key == "class" && class_package.length > 0 && starts_with(text, class_package);
            text              = shortened ? slice(text, class_package.length, text.length) : text;
            out               = out + (out.length > 1 ? ", " : "") + quoted_text(entry.key) + ": " + quoted_text(text);
        }
        return out + "}";
    }

    static AutoString8 option_text(const ColumnValue& value, const type::Type& type) {
        Optional<type::Basic> basic = type::as_basic(type);
        if (!basic) {
            return map_text(value, {});
        }
        if (type_matches_tag<Null>(value)) {
            return AutoString8(*basic == type::Basic::boolean ? "false" : "''");
        }
        return type::is_text(*basic) ? quoted_text(get<AutoString8>(value)) : value_text(value, *basic);
    }

    // the options of a CREATE TABLE after the first, which `row` of system_schema.tables holds
    static AutoString8 table_options_text(const schema::Table& tables, const row_store::Row& row) {
        AutoString8 out;
        for (const schema::builtin::TableOptionSpec& option : schema::builtin::TABLE_OPTIONS) {
            // @note no longer options in Cassandra, which still has their columns
            if (option.column == ss::tables::read_repair_chance || option.column == ss::tables::dclocal_read_repair_chance) {
                continue;
            }
            const schema::Column& col = tables.cols[option.column];
            out                       = out + (out.length > 0 ? "\n    AND " : "") + col.name + " = " + option_text(row[option.column], col.type);
        }
        return out;
    }

    static AutoString8 column_text(const schema::Column& col) {
        return "    "_as + quote_identifier(col.name) + " " + plexdb::to_str(col.type) + (col.is_static ? " static" : "");
    }

    static AutoString8 key_text(const schema::Table& tbl) {
        auto names = [&](const DynamicArray<U64>& cols) {
            DynamicArray<AutoString8> out;
            for (U64 ci : cols) {
                push_back(out, quote_identifier(tbl.cols[ci].name));
            }
            return join(out, ", ");
        };
        AutoString8 partition = names(tbl.partition_key_col_indices);
        if (tbl.partition_key_col_indices.length > 1) {
            partition = "("_as + partition + ")";
        }
        return "    PRIMARY KEY ("_as + partition + (schema::has_clustering_keys(tbl) ? ", "_as + names(tbl.clustering_key_col_indices) : ""_as) + ")";
    }

    // a dropped column whose name no live column has
    static bool only_dropped(const schema::Table& tbl, const schema::Column& col) {
        return col.dropped && !schema::find_column(tbl, col.name);
    }

    static AutoString8 columns_text(const schema::Table& tbl, bool with_dropped) {
        DynamicArray<AutoString8> lines;
        const bool                simple_key = tbl.partition_key_col_indices.length == 1 && !schema::has_clustering_keys(tbl);
        auto                      add        = [&](const DynamicArray<U64>& cols, bool multi_cell) {
            for (U64 ci : cols) {
                if (type::is_multi_cell(tbl.cols[ci].type) == multi_cell) {
                    push_back(lines, column_text(tbl.cols[ci]));
                }
            }
        };
        add(tbl.partition_key_col_indices, false);
        if (simple_key) {
            lines[0] += " PRIMARY KEY";
        }
        add(tbl.clustering_key_col_indices, false);
        add(tbl.static_col_indices, false);
        add(tbl.static_col_indices, true);
        add(tbl.regular_col_indices, false);
        add(tbl.regular_col_indices, true);
        for (const schema::Column& col : tbl.cols) {
            if (with_dropped && only_dropped(tbl, col)) {
                push_back(lines, column_text(col));
            }
        }
        if (!simple_key) {
            push_back(lines, key_text(tbl));
        }
        return join(lines, ",\n");
    }

    static AutoString8 clustering_order_text(const schema::Table& tbl) {
        DynamicArray<AutoString8> orders;
        for (U64 ci : tbl.clustering_key_col_indices) {
            push_back(orders, quote_identifier(tbl.cols[ci].name) + (tbl.cols[ci].clustering_order == Sort::DESC ? " DESC" : " ASC"));
        }
        return "CLUSTERING ORDER BY ("_as + join(orders, ", ") + ")";
    }

    // the statements that drop the columns `tbl` once had, so that the cells they left stay hidden
    static AutoString8 dropped_columns_text(String8 name, const schema::Table& tbl) {
        AutoString8 out;
        for (const schema::Column& col : tbl.cols) {
            if (col.dropped_at_us == MIN_S64 || (col.dropped && !only_dropped(tbl, col))) {
                continue;
            }
            AutoString8 column = quote_identifier(col.name);
            out                = out + "\nALTER TABLE " + name + " DROP " + column + " USING TIMESTAMP " + plexdb::to_str(col.dropped_at_us) + ";";
            if (!col.dropped) {
                out = out + "\nALTER TABLE " + name + " ADD " + column + " " + plexdb::to_str(col.type) + (col.is_static ? " static" : "") + ";";
            }
        }
        return out;
    }

    static AutoString8 virtual_text(String8 kind, String8 name, String8 structure) {
        return "/*\nWarning: "_as + kind + " " + name + " is a virtual " + (kind == "Table" ? "table" : "keyspace") + " and cannot be recreated with CQL.\nStructure, for reference:\n" + structure + ";\n*/";
    }

    static coroutine::Task<AutoString8> table_text(
        const schema::Schema& schema, pager::ReadHandle tx, const schema::Keyspace& ks, const schema::Table& tbl, bool with_internals
    ) {
        const AutoString8 name = qualified(ks.name, tbl.name);
        AutoString8       body = "TABLE "_as + name + " (\n" + columns_text(tbl, with_internals) + "\n) WITH ";
        if (ks.is_virtual) {
            co_return virtual_text("Table", name, "VIRTUAL "_as + body + "comment = ''");
        }
        if (with_internals) {
            body = body + "ID = " + plexdb::to_str(ColumnValue{tbl.id}, type::Basic::uuid) + "\n    AND ";
        }
        if (schema::has_clustering_keys(tbl)) {
            body = body + clustering_order_text(tbl) + "\n    AND ";
        }
        const schema::Table& tables = schema::store::builtin_table(schema, ss::tables::TABLE);
        row_store::Row       row    = co_await schema::store::read_table_row(tx, schema, ks.name, tbl.name);
        assert_true(row.length > 0, "a table of the schema has a system_schema.tables row");
        co_return "CREATE "_as + body + table_options_text(tables, row) + ";" + (with_internals ? dropped_columns_text(name, tbl) : ""_as);
    }

    static AutoString8 index_text(const schema::Keyspace& ks, const schema::Table& tbl, const schema::Index& index) {
        const schema::Column& col    = tbl.cols[index.col_idx];
        AutoString8           target = quote_identifier(col.name);
        switch (index.kind) {
            case schema::IndexKind::Values:
                target = schema::indexes_whole_value(col.type, index.kind) ? target : "values("_as + target + ")";
                break;
            case schema::IndexKind::Keys:
                target = "keys("_as + target + ")";
                break;
            case schema::IndexKind::Entries:
                target = "entries("_as + target + ")";
                break;
            case schema::IndexKind::Full:
                target = "full("_as + target + ")";
                break;
        }
        return "CREATE INDEX "_as + quote_identifier(index.name) + " ON " + qualified(ks.name, tbl.name) + " (" + target + ");";
    }

    static AutoString8 type_text(const schema::Keyspace& ks, const schema::UserType& type) {
        DynamicArray<AutoString8> fields;
        for (U64 i = 0; i < type.udt.field_names.length; i++) {
            push_back(fields, "    "_as + quote_identifier(type.udt.field_names[i]) + " " + plexdb::to_str(type.udt.field_types[i]));
        }
        return "CREATE TYPE "_as + qualified(ks.name, type.name) + " (\n" + join(fields, ",\n") + "\n);";
    }

    static coroutine::Task<AutoString8> keyspace_text(const schema::Schema& schema, pager::ReadHandle tx, const schema::Keyspace& ks) {
        const AutoString8 name = quote_identifier(ks.name);
        if (ks.is_virtual) {
            co_return virtual_text("Keyspace", name, "VIRTUAL KEYSPACE "_as + name);
        }
        row_store::Row row = co_await schema::store::read_keyspace_row(tx, schema, ks.name);
        assert_true(row.length > 0, "a keyspace of the schema has a system_schema.keyspaces row");
        co_return "CREATE KEYSPACE "_as + name + " WITH replication = " + map_text(row[ss::keyspaces::replication], "org.apache.cassandra.locator.") + " AND durable_writes = " + (ks.do_durable_writes ? "true" : "false") + ";";
    }

    // ========================================================================
    // rows
    // ========================================================================
    enum class Listing : U8 {
        Names,
        Statements,
    };

    struct Description {
        const schema::Schema& schema;
        pager::ReadHandle     tx;
        const Describe&       stmt;
        RowSink               sink;
        U64                   rows = 0;
    };

    static void begin(const RowSink& sink, Listing listing) {
        const type::Type   text = type::create_basic(type::Basic::text);
        const ResultColumn columns[]{
            {   .name = "keyspace_name"_as, .type = text},
            {            .name = "type"_as, .type = text},
            {            .name = "name"_as, .type = text},
            {.name = "create_statement"_as, .type = text},
        };
        sink.begin(sink.context, {
                                     .keyspace = "system", .table = "describe", .columns = {columns, listing == Listing::Names ? 3_u64 : 4_u64}
        });
    }

    static void send_name(Description& d, const schema::Keyspace& ks, String8 type, String8 name) {
        const ColumnValue values[]{quote_identifier(ks.name), AutoString8(type), quote_identifier(name)};
        d.sink.row(d.sink.context, {values, 3});
        d.rows++;
    }

    static void send(Description& d, const schema::Keyspace& ks, String8 type, String8 name, AutoString8 statement) {
        const ColumnValue values[]{quote_identifier(ks.name), AutoString8(type), quote_identifier(name), move(statement)};
        d.sink.row(d.sink.context, {values, 4});
        d.rows++;
    }

    static void send_index(Description& d, const schema::Keyspace& ks, const schema::Table& tbl, const schema::Index& index) {
        send(d, ks, "index", index.name, index_text(ks, tbl, index));
    }

    static void send_type(Description& d, const schema::Keyspace& ks, const schema::UserType& type) {
        send(d, ks, "type", type.name, type_text(ks, type));
    }

    static coroutine::Task<void> send_table(Description& d, const schema::Keyspace& ks, const schema::Table& tbl) {
        send(d, ks, "table", tbl.name, co_await table_text(d.schema, d.tx, ks, tbl, d.stmt.with_internals));
        for (const schema::Index* index : by_name<schema::Index>(tbl.indexes)) {
            send_index(d, ks, tbl, *index);
        }
    }

    // a type comes after the types its fields name
    static DynamicArray<const schema::UserType*> by_dependency(const schema::Keyspace& ks) {
        DynamicArray<const schema::UserType*> waiting = by_name<schema::UserType>(ks.types->types);
        DynamicArray<const schema::UserType*> out;
        while (waiting.length > 0) {
            DynamicArray<const schema::UserType*> blocked;
            for (const schema::UserType* type : waiting) {
                bool ready = true;
                for (const type::Type& field : type->udt.field_types) {
                    for (const schema::UserType* other : waiting) {
                        ready = ready && !schema::type_references_udt(field, &other->udt);
                    }
                }
                push_back(ready ? out : blocked, type);
            }
            assert_true(blocked.length < waiting.length, "user types do not contain themselves");
            waiting = move(blocked);
        }
        return out;
    }

    static coroutine::Task<void> send_keyspace(Description& d, const schema::Keyspace& ks) {
        send(d, ks, "keyspace", ks.name, co_await keyspace_text(d.schema, d.tx, ks));
        if (d.stmt.only_keyspace) {
            co_return;
        }
        for (const schema::UserType* type : by_dependency(ks)) {
            send_type(d, ks, *type);
        }
        for (const schema::Table* tbl : by_name<schema::Table>(ks.tbls)) {
            co_await send_table(d, ks, *tbl);
        }
    }

    // ========================================================================
    // lookup
    // ========================================================================
    static const schema::UserType* find_type(const schema::Keyspace& ks, String8 name) {
        for (const schema::UserType& type : ks.types->types) {
            if (String8(type.name) == name) {
                return &type;
            }
        }
        return nullptr;
    }

    static const schema::Table* find_indexed_table(const schema::Keyspace& ks, String8 index) {
        for (const schema::Table& tbl : ks.tbls) {
            if (find(tbl.indexes_by_name, index) != nullptr) {
                return &tbl;
            }
        }
        return nullptr;
    }

    static ExecutionResult not_found(const Describe& stmt, String8 keyspace) {
        const AutoString8& name  = stmt.name->table_name;
        auto               error = [&](String8 what, String8 where) {
            return invalid(AutoString8(what) + "'" + name + "' not found in " + where + "'" + keyspace + "'");
        };
        switch (stmt.kind) {
            case Describe::Kind::Table:
                return error("Table ", "keyspace ");
            case Describe::Kind::Type:
                return error("User defined type ", "");
            case Describe::Kind::Index:
                return error("Table for existing index ", "");
            case Describe::Kind::Function:
                return error("User defined function ", "");
            case Describe::Kind::Aggregate:
                return error("User defined aggregate ", "");
            case Describe::Kind::MaterializedView:
                return error("Materialized view ", "");
            default:
                return error("", "keyspace ");
        }
    }

    static ExecutionResult no_keyspace(String8 name) {
        return invalid("'"_as + name + "' not found in keyspaces");
    }

    // ========================================================================
    // statements
    // ========================================================================
    static ExecutionResult describe_cluster(const LocalNode& node, String8 session_keyspace, RowSink sink) {
        const type::Type   text      = type::create_basic(type::Basic::text);
        const type::Type   ownership = type::create_map(text, type::create_list(text, true));
        const ResultColumn columns[]{
            {        .name = "cluster"_as,      .type = text},
            {    .name = "partitioner"_as,      .type = text},
            {         .name = "snitch"_as,      .type = text},
            {.name = "range_ownership"_as, .type = ownership},
        };
        const U8*   octets  = &node.address.octets[0];
        AutoString8 address = fmt("/%u.%u.%u.%u:%u", unsigned(octets[0]), unsigned(octets[1]), unsigned(octets[2]), unsigned(octets[3]), unsigned(node.native_port));

        DynamicArray<NestedColumnValue> owners;
        push_back(owners, NestedColumnValue{ColumnValue{move(address)}});
        Map ranges;
        insert(ranges, NestedColumnValue{ColumnValue{AutoString8(NODE_TOKEN)}}, NestedColumnValue{ColumnValue{move(owners)}});
        const ColumnValue values[]{AutoString8(CLUSTER_NAME), "Murmur3Partitioner"_as, "SimpleSnitch"_as, move(ranges)};

        // @note who owns which range depends on a keyspace's replication
        const U64 shown = session_keyspace.length > 0 ? 4 : 3;
        sink.begin(sink.context, {
                                     .keyspace = "system", .table = "describe", .columns = {columns, shown}
        });
        sink.row(sink.context, {values, shown});
        return Rows{.count = 1};
    }

    static ExecutionResult describe_names(Description& d, String8 session_keyspace) {
        begin(d.sink, Listing::Names);
        for (const schema::Keyspace* ks : by_name<schema::Keyspace>(d.schema.keyspaces)) {
            if (d.stmt.kind == Describe::Kind::Keyspaces) {
                send_name(d, *ks, "keyspace", ks->name);
                continue;
            }
            if (session_keyspace.length > 0 && session_keyspace != String8(ks->name)) {
                continue;
            }
            if (d.stmt.kind == Describe::Kind::Tables) {
                for (const schema::Table* tbl : by_name<schema::Table>(ks->tbls)) {
                    send_name(d, *ks, "table", tbl->name);
                }
            } else if (d.stmt.kind == Describe::Kind::Types) {
                for (const schema::UserType* type : by_name<schema::UserType>(ks->types->types)) {
                    send_name(d, *ks, "type", type->name);
                }
            }
        }
        return Rows{.count = d.rows};
    }

    static coroutine::Task<ExecutionResult> describe_schema(Description& d) {
        begin(d.sink, Listing::Statements);
        for (const schema::Keyspace* ks : by_name<schema::Keyspace>(d.schema.keyspaces)) {
            if (!ks->builtin || d.stmt.with_builtin) {
                co_await send_keyspace(d, *ks);
            }
        }
        co_return Rows{.count = d.rows};
    }

    static coroutine::Task<ExecutionResult> describe_keyspace(Description& d, String8 name) {
        const schema::Keyspace* ks = schema::read_keyspace(d.schema, name).value;
        if (ks == nullptr) {
            co_return no_keyspace(name);
        }
        begin(d.sink, Listing::Statements);
        co_await send_keyspace(d, *ks);
        co_return Rows{.count = d.rows};
    }

    static coroutine::Task<ExecutionResult> describe_element(Description& d, String8 keyspace) {
        const schema::Keyspace* ks = schema::read_keyspace(d.schema, keyspace).value;
        if (ks == nullptr) {
            co_return no_keyspace(keyspace);
        }
        const String8 name = d.stmt.name->table_name;
        const auto    is   = [&](Describe::Kind kind) {
            return d.stmt.kind == kind || d.stmt.kind == Describe::Kind::Any;
        };
        const schema::Table*    tbl     = is(Describe::Kind::Table) ? schema::read_table(*ks, name).value : nullptr;
        const schema::Table*    indexed = is(Describe::Kind::Index) ? find_indexed_table(*ks, name) : nullptr;
        const schema::UserType* type    = is(Describe::Kind::Type) ? find_type(*ks, name) : nullptr;
        if (tbl == nullptr && indexed == nullptr && type == nullptr) {
            co_return not_found(d.stmt, ks->name);
        }
        begin(d.sink, Listing::Statements);
        if (tbl != nullptr) {
            co_await send_table(d, *ks, *tbl);
        } else if (indexed != nullptr) {
            send_index(d, *ks, *indexed, indexed->indexes[*find(indexed->indexes_by_name, name)]);
        } else {
            send_type(d, *ks, *type);
        }
        co_return Rows{.count = d.rows};
    }

    coroutine::Task<ExecutionResult> execute_describe(
        const LocalNode& node, const schema::Schema& schema, pager::ReadHandle tx, const Describe& stmt, String8 session_keyspace,
        RowSink sink
    ) {
        Description d{.schema = schema, .tx = tx, .stmt = stmt, .sink = sink};
        switch (stmt.kind) {
            case Describe::Kind::Cluster:
                co_return describe_cluster(node, session_keyspace, sink);
            case Describe::Kind::Schema:
                co_return co_await describe_schema(d);
            case Describe::Kind::Keyspaces:
            case Describe::Kind::Tables:
            case Describe::Kind::Types:
            case Describe::Kind::Functions:
            case Describe::Kind::Aggregates:
                co_return describe_names(d, session_keyspace);
            default:
                break;
        }
        if (stmt.kind == Describe::Kind::Any && !stmt.name->keyspace_name && schema::read_keyspace(schema, stmt.name->table_name).value != nullptr) {
            co_return co_await describe_keyspace(d, stmt.name->table_name);
        }
        String8 keyspace = session_keyspace;
        if (stmt.kind == Describe::Kind::Keyspace && stmt.name) {
            keyspace = stmt.name->table_name;
        } else if (stmt.name && stmt.name->keyspace_name) {
            keyspace = *stmt.name->keyspace_name;
        }
        if (keyspace.length == 0) {
            co_return stmt.kind == Describe::Kind::Any ? no_keyspace(stmt.name->table_name) : invalid("No keyspace specified and no current keyspace");
        }
        if (stmt.kind == Describe::Kind::Keyspace) {
            co_return co_await describe_keyspace(d, keyspace);
        }
        co_return co_await describe_element(d, keyspace);
    }
}
