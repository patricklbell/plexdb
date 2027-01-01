module;
#include <coroutine>

module cql.engine.schema.store;

import plexdb.btree;
import plexdb.btree.types;
import plexdb.directory;
import plexdb.os;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.engine.schema.builtin;
import cql.engine.schema.types;
import cql.engine.storage.clustering_compare;

namespace cql::schema::store {
    namespace spec = cql::schema::builtin;
    namespace ss   = spec::system_schema;

    using engine::row_store::delete_rows;
    using engine::row_store::empty_row;
    using engine::row_store::put_row;
    using engine::row_store::read_all;
    using engine::row_store::read_rows;

    // Root directory entries: the page of the plexdb_storage B-tree, the storage format, and a
    // hash of the built-in tables' definitions the database was last opened with.
    constexpr char STORAGE_ENTRY[] = "cql.storage";
    constexpr char FORMAT_ENTRY[]  = "cql.format";
    constexpr char BUILTIN_ENTRY[] = "cql.builtin";

    static const String8 STORAGE_TABLE     = "table";
    static const String8 STORAGE_DELETIONS = "deletions";
    static const String8 STORAGE_INDEX     = "index";
    static const String8 STORAGE_COLUMN    = "column";

    // ========================================================================
    // values
    // ========================================================================
    static String8 cstr(const char* s) {
        return String8(s, __builtin_strlen(s));
    }

    static NestedColumnValue nested(String8 s) {
        return NestedColumnValue{ColumnValue{AutoString8(s)}};
    }

    static String8 text_of(const ColumnValue& v) {
        return type_matches_tag<AutoString8>(v) ? String8(get<AutoString8>(v)) : String8{};
    }

    static S64 bigint_of(const ColumnValue& v) {
        return type_matches_tag<S64>(v) ? get<S64>(v) : 0;
    }

    static S32 int_of(const ColumnValue& v, S32 otherwise = 0) {
        return type_matches_tag<S32>(v) ? get<S32>(v) : otherwise;
    }

    static DynamicArray<String8> text_list_of(const ColumnValue& v) {
        DynamicArray<String8> out;
        if (type_matches_tag<DynamicArray<NestedColumnValue>>(v)) {
            for (const NestedColumnValue& e : get<DynamicArray<NestedColumnValue>>(v)) {
                push_back(out, text_of(e.value));
            }
        }
        return out;
    }

    static String8 text_map_get(const ColumnValue& v, String8 key) {
        if (!type_matches_tag<DynamicTaggedMap<NestedColumnValue, NestedColumnValue>>(v)) {
            return {};
        }
        const NestedColumnValue* found = find(get<DynamicTaggedMap<NestedColumnValue, NestedColumnValue>>(v), nested(key));
        return found != nullptr ? text_of(found->value) : String8{};
    }

    static ColumnValue text_map(TArrayView<const String8, U64> keys_and_values) {
        DynamicTaggedMap<NestedColumnValue, NestedColumnValue> m;
        for (U64 i = 0; i + 1 < keys_and_values.length; i += 2) {
            insert(m, nested(keys_and_values[i]), nested(keys_and_values[i + 1]));
        }
        return ColumnValue{move(m)};
    }

    // A row of `tbl` with its first key columns, partition then clustering, set to `key`.
    static Row key_row(const Table& tbl, TArrayView<const String8, U64> key) {
        Row row = empty_row(tbl);
        U64 i   = 0;
        for (U64 ci : tbl.partition_key_col_indices) {
            if (i < key.length) {
                row[ci] = ColumnValue{AutoString8(key[i++])};
            }
        }
        for (U64 ci : tbl.clustering_key_col_indices) {
            if (i < key.length) {
                row[ci] = ColumnValue{AutoString8(key[i++])};
            }
        }
        return row;
    }

    template<typename... Names>
    static Row key_of(const Table& tbl, Names... names) {
        const String8 key[] = {String8(names)...};
        return key_row(tbl, {key, sizeof...(Names)});
    }

    UUID new_table_id() {
        UUID id{};
        os::random_bytes(&id.value[0], UUID::length);
        id.value[6] = static_cast<U8>((id.value[6] & 0x0f) | 0x40);
        id.value[8] = static_cast<U8>((id.value[8] & 0x3f) | 0x80);
        return id;
    }

    // ========================================================================
    // changes
    // ========================================================================
    void mark_keyspace(Changes& changes, String8 keyspace) {
        push_back(changes.keyspaces, AutoString8(keyspace));
    }

    void mark_table(Changes& changes, String8 keyspace, String8 table) {
        push_back(changes.tables, Pair<AutoString8, AutoString8>{AutoString8(keyspace), AutoString8(table)});
    }

    bool any(const Changes& changes) {
        return changes.keyspaces.length > 0 || changes.tables.length > 0;
    }

    // ========================================================================
    // built-in tables
    // ========================================================================
    const Table& builtin_table(const Schema& schema, U16 index) {
        const spec::TableSpec& t  = spec::TABLES[index];
        Keyspace*              ks = read_keyspace(schema, cstr(t.keyspace)).value;
        assert_true(ks != nullptr, "built-in keyspace missing from the schema");
        Table* tbl = read_table(*ks, cstr(t.name)).value;
        assert_true(tbl != nullptr, "built-in table missing from the schema");
        return *tbl;
    }

    static Table make_builtin_table(U16 index, U64 partition_page, const Shared<UserTypes>& types) {
        const spec::TableSpec& t = spec::TABLES[index];
        DynamicArray<Column>   cols;
        reserve(cols, U64(t.column_count));
        for (U16 i = 0; i < t.column_count; i++) {
            const spec::ColumnSpec& c    = t.columns[i];
            Result<type::Type>      type = resolve_type_text(nullptr, cstr(t.keyspace), cstr(c.type));
            assert_true_always(type.error == Error::None, "a built-in column's type does not parse");
            push_back(cols, Column{
                                .name             = AutoString8(cstr(c.name)),
                                .type             = move(type.value),
                                .key_kind         = c.role == spec::ColumnRole::PartitionKey ? KeyKind::PartitionKey : c.role == spec::ColumnRole::Clustering ? KeyKind::ClusteringKey
                                                                                                                                                              : KeyKind::None,
                                .key_position     = c.position,
                                .clustering_order = c.descending ? Sort::DESC : Sort::ASC,
                            });
        }
        return make_table(TableDescriptor{
            .name           = AutoString8(cstr(t.name)),
            .id             = UUID{t.id},
            .builtin        = index,
            .generated      = t.generated,
            .cols           = move(cols),
            .indexes        = {},
            .partition_page = partition_page,
            .options        = {},
            .types          = types,
        });
    }

    // The built-in keyspaces, their stored tables reading the pages `storage_rows` record.
    static Schema builtin_schema(U64 storage_page, const DynamicArray<Row>& storage_rows) {
        Schema schema;
        for (const spec::KeyspaceSpec& k : spec::KEYSPACES) {
            Shared<UserTypes> types = make_shared<UserTypes>();
            types->keyspace         = AutoString8(cstr(k.name));
            Keyspace ks{
                .name               = AutoString8(cstr(k.name)),
                .builtin            = true,
                .is_virtual         = k.is_virtual,
                .tbls               = {},
                .tbls_by_name       = {},
                .types              = move(types),
                .replication_class  = k.is_virtual ? ReplicationClass::Unknown : ReplicationClass::LocalStrategy,
                .replication_factor = 0,
                .do_durable_writes  = true,
            };
            for (U16 i = 0; i < spec::TABLE_COUNT; i++) {
                if (cstr(spec::TABLES[i].keyspace) != String8(ks.name)) {
                    continue;
                }
                U64 page = i == ss::plexdb_storage::TABLE ? storage_page : 0;
                for (const Row& row : storage_rows) {
                    if (text_of(row[ss::plexdb_storage::kind]) == STORAGE_TABLE && text_of(row[ss::plexdb_storage::keyspace_name]) == cstr(spec::TABLES[i].keyspace) && text_of(row[ss::plexdb_storage::table_name]) == cstr(spec::TABLES[i].name)) {
                        page = static_cast<U64>(bigint_of(row[ss::plexdb_storage::root_page]));
                    }
                }
                put_table(ks, make_builtin_table(i, page, ks.types));
            }
            put_keyspace(schema, move(ks));
        }
        return schema;
    }

    static coroutine::Task<DynamicArray<Row>> read_builtin_storage_rows(pager::ReadHandle tx, const Table& storage) {
        DynamicArray<Row> rows;
        for (const spec::KeyspaceSpec& k : spec::KEYSPACES) {
            if (!k.is_virtual) {
                for (Row& row : co_await read_rows(tx, storage, key_of(storage, cstr(k.name)))) {
                    push_back(rows, move(row));
                }
            }
        }
        co_return rows;
    }

    static coroutine::Task<Schema> load_builtin_schema(pager::ReadHandle tx) {
        Optional<U64> storage_page = co_await directory::find(tx, cstr(STORAGE_ENTRY));
        assert_true_always(storage_page.has_value(), "the database has no CQL schema: it is damaged, or was never created");
        Table             storage = make_builtin_table(ss::plexdb_storage::TABLE, *storage_page, make_shared<UserTypes>());
        DynamicArray<Row> rows    = co_await read_builtin_storage_rows(tx, storage);
        co_return builtin_schema(*storage_page, rows);
    }

    static U64 builtin_hash() {
        U64  h   = 0xcbf29ce484222325ULL;
        auto mix = [&h](String8 s) {
            for (U64 i = 0; i < s.length; i++) {
                h = (h ^ static_cast<U8>(s.data[i])) * 0x100000001b3ULL;
            }
            h = (h ^ 0xff) * 0x100000001b3ULL;
        };
        for (const spec::KeyspaceSpec& k : spec::KEYSPACES) {
            mix(cstr(k.name));
            mix(k.is_virtual ? "virtual" : "stored");
        }
        for (const spec::TableSpec& t : spec::TABLES) {
            mix(cstr(t.keyspace));
            mix(cstr(t.name));
            mix(t.generated ? "generated" : "stored");
            for (U16 i = 0; i < t.column_count; i++) {
                const spec::ColumnSpec& c = t.columns[i];
                mix(cstr(c.name));
                mix(cstr(c.type));
                h = (h ^ (static_cast<U64>(c.role) << 32 | static_cast<U64>(c.position) << 1 | c.descending)) * 0x100000001b3ULL;
            }
        }
        for (const spec::TableOptionSpec& o : spec::TABLE_OPTIONS) {
            mix(cstr(o.name));
            mix(cstr(o.default_text));
            h = (h ^ static_cast<U64>(o.default_number * 1000000.0)) * 0x100000001b3ULL;
            for (U16 i = 0; i < o.default_pair_count; i++) {
                mix(cstr(o.default_pairs[i]));
            }
        }
        return h;
    }

    // ========================================================================
    // rows
    // ========================================================================
    static ColumnValue option_default(const spec::TableOptionSpec& o, const type::Type& column_type) {
        if (!type_matches_tag<type::Basic>(column_type.value)) {
            DynamicArray<String8> pairs;
            for (U16 i = 0; i < o.default_pair_count; i++) {
                push_back(pairs, cstr(o.default_pairs[i]));
            }
            return text_map({pairs.ptr, pairs.length});
        }
        switch (get<type::Basic>(column_type.value)) {
            case type::Basic::boolean:
                return ColumnValue{U8(o.default_number != 0.0)};
            case type::Basic::double_:
                return ColumnValue{F64(o.default_number)};
            case type::Basic::int_:
                return ColumnValue{S32(o.default_number)};
            default:
                return ColumnValue{AutoString8(cstr(o.default_text))};
        }
    }

    Row new_table_row(const Schema& schema, String8 keyspace, String8 name, const UUID& id) {
        const Table& tables = builtin_table(schema, ss::tables::TABLE);
        Row          row    = key_of(tables, keyspace, name);
        row[ss::tables::id] = ColumnValue{id};
        DynamicTaggedSet<NestedColumnValue> flags{};
        insert(flags, nested("compound"));
        row[ss::tables::flags] = ColumnValue{move(flags)};
        for (const spec::TableOptionSpec& o : spec::TABLE_OPTIONS) {
            row[o.column] = option_default(o, tables.cols[o.column].type);
        }
        return row;
    }

    static String8 kind_text(KeyKind key_kind, bool is_static) {
        switch (key_kind) {
            case KeyKind::PartitionKey:
                return "partition_key";
            case KeyKind::ClusteringKey:
                return "clustering";
            default:
                return is_static ? String8("static") : String8("regular");
        }
    }

    Row describe_column(const Table& columns, String8 keyspace, String8 table, const Column& col) {
        String8 name                       = col.name;
        Row     row                        = key_of(columns, keyspace, table, name);
        row[ss::columns::clustering_order] = ColumnValue{AutoString8(col.key_kind != KeyKind::ClusteringKey ? String8("none") : col.clustering_order == Sort::DESC ? String8("desc")
                                                                                                                                                                   : String8("asc"))};
        Blob name_bytes;
        resize(name_bytes.value, name.length);
        os::memory_copy(name_bytes.value.ptr, name.data, name.length);
        row[ss::columns::column_name_bytes] = ColumnValue{move(name_bytes)};
        row[ss::columns::kind]              = ColumnValue{AutoString8(kind_text(col.key_kind, col.is_static))};
        row[ss::columns::position]          = ColumnValue{S32(col.key_kind == KeyKind::None ? -1 : S32(col.key_position))};
        row[ss::columns::type]              = ColumnValue{to_str(col.type)};
        return row;
    }

    static Row storage_row(const Table& storage, String8 keyspace, String8 table, String8 kind, String8 name) {
        return key_of(storage, keyspace, table, kind, name);
    }

    static coroutine::Task<void> put_storage_page(pager::WriteHandle tx, const Table& storage, String8 keyspace, String8 table, String8 kind, String8 name, U64 page) {
        Row row                            = storage_row(storage, keyspace, table, kind, name);
        row[ss::plexdb_storage::root_page] = ColumnValue{S64(page)};
        co_await put_row(tx, storage, row);
    }

    static coroutine::Task<void> put_storage_slot(pager::WriteHandle tx, const Table& storage, String8 keyspace, String8 table, String8 name, U64 slot) {
        Row row                       = storage_row(storage, keyspace, table, STORAGE_COLUMN, name);
        row[ss::plexdb_storage::slot] = ColumnValue{S32(slot)};
        co_await put_row(tx, storage, row);
    }

    // ========================================================================
    // open
    // ========================================================================
    // Writes the rows describing the built-in keyspaces and their stored tables.
    static coroutine::Task<void> write_builtin_rows(pager::WriteHandle tx, const Schema& schema) {
        const Table& keyspaces = builtin_table(schema, ss::keyspaces::TABLE);
        const Table& tables    = builtin_table(schema, ss::tables::TABLE);
        const Table& columns   = builtin_table(schema, ss::columns::TABLE);
        for (const spec::KeyspaceSpec& k : spec::KEYSPACES) {
            if (k.is_virtual) {
                continue;
            }
            String8 ks = cstr(k.name);
            co_await delete_rows(tx, tables, key_of(tables, ks));
            co_await delete_rows(tx, columns, key_of(columns, ks));
            Row row                            = key_of(keyspaces, ks);
            row[ss::keyspaces::durable_writes] = ColumnValue{U8(1)};
            const String8 replication[]        = {"class", cstr(k.replication_class)};
            row[ss::keyspaces::replication]    = text_map({replication, 2});
            co_await put_row(tx, keyspaces, row);
        }
        // @note a generated table of a stored keyspace, such as system.local, is described here as in Cassandra
        for (U16 i = 0; i < spec::TABLE_COUNT; i++) {
            const spec::TableSpec& t = spec::TABLES[i];
            if (read_keyspace(schema, cstr(t.keyspace)).value->is_virtual) {
                continue;
            }
            const Table& tbl = builtin_table(schema, i);
            co_await put_row(tx, tables, new_table_row(schema, cstr(t.keyspace), cstr(t.name), tbl.id));
            for (const Column& col : tbl.cols) {
                co_await put_row(tx, columns, describe_column(columns, cstr(t.keyspace), cstr(t.name), col));
            }
        }
    }

    static coroutine::Task<U64> create_partition_btree(pager::WriteHandle tx) {
        co_return co_await btree::create_paged(tx, ClusteringKeyPolicy{}, btree::FixedValuePolicy<sizeof(PartitionEntry)>{});
    }

    coroutine::Task<void> open(pager::WriteHandle tx) {
        co_await directory::ensure(tx);
        U64           hash         = builtin_hash();
        Optional<U64> storage_page = co_await directory::find(tx, cstr(STORAGE_ENTRY));
        if (storage_page) {
            Optional<U64> format = co_await directory::find(tx, cstr(FORMAT_ENTRY));
            assert_true_always(format.has_value() && *format == SCHEMA_FORMAT_VERSION, "database was written by a build with another storage format");
            Optional<U64> stored_hash = co_await directory::find(tx, cstr(BUILTIN_ENTRY));
            if (stored_hash && *stored_hash == hash) {
                co_return;
            }
        } else {
            storage_page = co_await create_partition_btree(tx);
            co_await directory::set(tx, cstr(STORAGE_ENTRY), *storage_page);
            co_await directory::set(tx, cstr(FORMAT_ENTRY), SCHEMA_FORMAT_VERSION);
        }

        // @note a built-in table keeps its B-tree across builds; one this build adds gets a new one
        Table             storage = make_builtin_table(ss::plexdb_storage::TABLE, *storage_page, make_shared<UserTypes>());
        DynamicArray<Row> rows    = co_await read_builtin_storage_rows(tx, storage);
        Schema            schema  = builtin_schema(*storage_page, rows);
        for (U16 i = 0; i < spec::TABLE_COUNT; i++) {
            const spec::TableSpec& t = spec::TABLES[i];
            if (t.generated) {
                continue;
            }
            if (builtin_table(schema, i).partition_page == 0) {
                Keyspace ks = *read_keyspace(schema, cstr(t.keyspace)).value;
                put_table(ks, make_builtin_table(i, co_await create_partition_btree(tx), ks.types));
                put_keyspace(schema, move(ks));
            }
            co_await put_storage_page(tx, storage, cstr(t.keyspace), cstr(t.name), STORAGE_TABLE, "", builtin_table(schema, i).partition_page);
        }
        co_await write_builtin_rows(tx, schema);
        co_await directory::set(tx, cstr(BUILTIN_ENTRY), hash);
    }

    // ========================================================================
    // load
    // ========================================================================
    static DynamicArray<const Row*> rows_of_table(const DynamicArray<Row>& rows, U64 table_slot, String8 table) {
        DynamicArray<const Row*> out;
        for (const Row& row : rows) {
            if (text_of(row[table_slot]) == table) {
                push_back(out, &row);
            }
        }
        return out;
    }

    static coroutine::Task<Shared<UserTypes>> load_types(pager::ReadHandle tx, const Schema& schema, String8 keyspace) {
        const Table&      types_table = builtin_table(schema, ss::types::TABLE);
        Shared<UserTypes> types       = make_shared<UserTypes>();
        types->keyspace               = AutoString8(keyspace);
        DynamicArray<Row> rows        = co_await read_rows(tx, types_table, key_of(types_table, keyspace));
        // @note every type is named before any field type resolves, so types may refer to each other
        for (const Row& row : rows) {
            UserType& t = emplace_back(types->types, UserType{})->value;
            t.name      = AutoString8(text_of(row[ss::types::type_name]));
            for (String8 field : text_list_of(row[ss::types::field_names])) {
                push_back(t.field_names, AutoString8(field));
            }
            t.udt.keyspace = String8(types->keyspace);
            t.udt.name     = String8(t.name);
            for (const AutoString8& field : t.field_names) {
                push_back(t.udt.field_names, String8(field));
            }
            insert(types->by_name, String8(t.name), &t.udt);
        }
        U64 i = 0;
        for (UserType& t : types->types) {
            for (String8 text : text_list_of(rows[i++][ss::types::field_types])) {
                Result<type::Type> field = resolve_type_text(&*types, keyspace, text);
                assert_true_always(field.error == Error::None, "a stored field type does not resolve");
                push_back(t.udt.field_types, move(field.value));
            }
        }
        co_return types;
    }

    static IndexKind index_kind_of(String8 target, String8* column) {
        struct Selector {
            String8   name;
            IndexKind kind;
        };
        static const Selector SELECTORS[] = {
            {   "keys(",    IndexKind::Keys},
            { "values(",  IndexKind::Values},
            {"entries(", IndexKind::Entries},
            {   "full(",    IndexKind::Full},
        };
        *column = target;
        for (const Selector& s : SELECTORS) {
            if (target.length > s.name.length && String8(target.data, s.name.length) == s.name) {
                *column = String8(target.data + s.name.length, target.length - s.name.length - 1);
                return s.kind;
            }
        }
        return IndexKind::Values;
    }

    static String8 unquote(String8 name, AutoString8& storage) {
        if (name.length < 2 || name.data[0] != '"') {
            return name;
        }
        storage = AutoString8();
        for (U64 i = 1; i + 1 < name.length; i++) {
            append(storage, String8(name.data + i, 1));
            i += name.data[i] == '"' ? 1 : 0;
        }
        return String8(storage);
    }

    struct TableRows {
        const Row*               table;
        DynamicArray<const Row*> columns;
        DynamicArray<const Row*> dropped;
        DynamicArray<const Row*> indexes;
        DynamicArray<const Row*> storage;
    };

    static Table build_table(String8 keyspace, const TableRows& rows, const Shared<UserTypes>& types) {
        DynamicTaggedMap<String8, U64> slots;
        DynamicTaggedMap<String8, U64> index_pages;
        U64                            slot_count     = 0;
        U64                            partition_page = 0;
        U64                            deletions_page = 0;
        for (const Row* row : rows.storage) {
            String8 kind = text_of((*row)[ss::plexdb_storage::kind]);
            String8 name = text_of((*row)[ss::plexdb_storage::name]);
            if (kind == STORAGE_TABLE) {
                partition_page = static_cast<U64>(bigint_of((*row)[ss::plexdb_storage::root_page]));
            } else if (kind == STORAGE_DELETIONS) {
                deletions_page = static_cast<U64>(bigint_of((*row)[ss::plexdb_storage::root_page]));
            } else if (kind == STORAGE_INDEX) {
                insert(index_pages, name, static_cast<U64>(bigint_of((*row)[ss::plexdb_storage::root_page])));
            } else if (kind == STORAGE_COLUMN) {
                U64 slot = static_cast<U64>(int_of((*row)[ss::plexdb_storage::slot]));
                insert(slots, name, slot);
                slot_count = max(slot_count, slot + 1);
            }
        }
        assert_true_always(partition_page != 0, "a stored table has no B-tree");

        DynamicArray<Column> cols;
        resize(cols, slot_count);
        for (Column& col : cols) {
            col = Column{.dropped = true, .name = {}, .type = type::create_basic(type::Basic::blob)};
        }
        auto resolve = [&](String8 text) {
            Result<type::Type> type = resolve_type_text(&*types, keyspace, text);
            assert_true_always(type.error == Error::None, "a stored column type does not resolve");
            return move(type.value);
        };
        for (const Row* row : rows.dropped) {
            String8    name = text_of((*row)[ss::dropped_columns::column_name]);
            const U64* slot = find(slots, name);
            if (slot == nullptr) {
                continue;
            }
            cols[*slot] = Column{
                .dropped       = true,
                .dropped_at_us = bigint_of((*row)[ss::dropped_columns::dropped_time]) * 1000,
                .is_static     = text_of((*row)[ss::dropped_columns::kind]) == "static",
                .name          = AutoString8(name),
                .type          = resolve(text_of((*row)[ss::dropped_columns::type])),
            };
        }
        for (const Row* row : rows.columns) {
            String8    name = text_of((*row)[ss::columns::column_name]);
            const U64* slot = find(slots, name);
            assert_true_always(slot != nullptr, "a stored column has no storage slot");
            String8 kind = text_of((*row)[ss::columns::kind]);
            cols[*slot]  = Column{
                 .dropped          = false,
                 .dropped_at_us    = cols[*slot].dropped_at_us,
                 .is_static        = kind == "static",
                 .name             = AutoString8(name),
                 .type             = resolve(text_of((*row)[ss::columns::type])),
                 .key_kind         = kind == "partition_key" ? KeyKind::PartitionKey : kind == "clustering" ? KeyKind::ClusteringKey
                                                                                                            : KeyKind::None,
                 .key_position     = static_cast<U16>(max(int_of((*row)[ss::columns::position]), 0)),
                 .clustering_order = text_of((*row)[ss::columns::clustering_order]) == "desc" ? Sort::DESC : Sort::ASC,
            };
        }

        DynamicArray<IndexDescriptor> indexes;
        for (const Row* row : rows.indexes) {
            String8       name = text_of((*row)[ss::indexes::index_name]);
            String8       target_column;
            IndexKind     kind = index_kind_of(text_map_get((*row)[ss::indexes::options], "target"), &target_column);
            AutoString8   unquoted;
            String8       column = unquote(target_column, unquoted);
            Optional<U64> col;
            for (U64 ci = 0; ci < cols.length; ci++) {
                if (!cols[ci].dropped && String8(cols[ci].name) == column) {
                    col = ci;
                }
            }
            const U64* page = find(index_pages, name);
            assert_true_always(col.has_value() && page != nullptr, "a stored index names no column or has no B-tree");
            push_back(indexes, IndexDescriptor{.name = AutoString8(name), .col_idx = *col, .kind = kind, .btree_page = *page});
        }

        const Row& table = *rows.table;
        return make_table(TableDescriptor{
            .name           = AutoString8(text_of(table[ss::tables::table_name])),
            .id             = get<UUID>(table[ss::tables::id]),
            .builtin        = NOT_BUILTIN,
            .generated      = false,
            .cols           = move(cols),
            .indexes        = move(indexes),
            .partition_page = partition_page,
            .deletions_page = deletions_page,
            .options        = TableOptions{
                                           .default_ttl_ms   = S64(int_of(table[ss::tables::default_time_to_live])) * 1000,
                                           .gc_grace_seconds = int_of(table[ss::tables::gc_grace_seconds], 864000),
                                           },
            .types = types,
        });
    }

    static coroutine::Task<Optional<Keyspace>> load_keyspace(pager::ReadHandle tx, const Schema& schema, String8 name) {
        const Table&      keyspaces = builtin_table(schema, ss::keyspaces::TABLE);
        DynamicArray<Row> ks_rows   = co_await read_rows(tx, keyspaces, key_of(keyspaces, name));
        if (ks_rows.length == 0) {
            co_return Optional<Keyspace>{};
        }
        const Row&       ks_row            = ks_rows[0];
        ReplicationClass replication_class = text_map_get(ks_row[ss::keyspaces::replication], "class") == "org.apache.cassandra.locator.NetworkTopologyStrategy" ? ReplicationClass::NetworkTopologyStrategy : ReplicationClass::SimpleStrategy;
        String8          factor            = text_map_get(ks_row[ss::keyspaces::replication], replication_class == ReplicationClass::SimpleStrategy ? String8("replication_factor") : String8("datacenter1"));
        Keyspace         ks{
                    .name               = AutoString8(name),
                    .builtin            = false,
                    .is_virtual         = false,
                    .tbls               = {},
                    .tbls_by_name       = {},
                    .types              = co_await load_types(tx, schema, name),
                    .replication_class  = replication_class,
                    .replication_factor = static_cast<U64>(max(s64_from_str(factor), S64(1))),
                    .do_durable_writes  = !type_matches_tag<U8>(ks_row[ss::keyspaces::durable_writes]) || get<U8>(ks_row[ss::keyspaces::durable_writes]) != 0,
        };

        const Table&      tables       = builtin_table(schema, ss::tables::TABLE);
        const Table&      columns      = builtin_table(schema, ss::columns::TABLE);
        const Table&      indexes      = builtin_table(schema, ss::indexes::TABLE);
        const Table&      storage      = builtin_table(schema, ss::plexdb_storage::TABLE);
        DynamicArray<Row> table_rows   = co_await read_rows(tx, tables, key_of(tables, name));
        DynamicArray<Row> column_rows  = co_await read_rows(tx, columns, key_of(columns, name));
        DynamicArray<Row> dropped_rows = co_await read_rows(tx, builtin_table(schema, ss::dropped_columns::TABLE), key_of(builtin_table(schema, ss::dropped_columns::TABLE), name));
        DynamicArray<Row> index_rows   = co_await read_rows(tx, indexes, key_of(indexes, name));
        DynamicArray<Row> storage_rows = co_await read_rows(tx, storage, key_of(storage, name));
        // @profile grouping is O(tables × rows); rows arrive sorted by table, so a merge would do
        for (const Row& row : table_rows) {
            String8   table = text_of(row[ss::tables::table_name]);
            TableRows rows{
                .table   = &row,
                .columns = rows_of_table(column_rows, ss::columns::table_name, table),
                .dropped = rows_of_table(dropped_rows, ss::dropped_columns::table_name, table),
                .indexes = rows_of_table(index_rows, ss::indexes::table_name, table),
                .storage = rows_of_table(storage_rows, ss::plexdb_storage::table_name, table),
            };
            put_table(ks, build_table(name, rows, ks.types));
        }
        co_return move(ks);
    }

    static coroutine::Task<Optional<Table>> load_table_of(pager::ReadHandle tx, const Schema& schema, String8 keyspace, const Shared<UserTypes>& types, String8 table) {
        const Table&      tables     = builtin_table(schema, ss::tables::TABLE);
        const Table&      columns    = builtin_table(schema, ss::columns::TABLE);
        const Table&      indexes    = builtin_table(schema, ss::indexes::TABLE);
        const Table&      storage    = builtin_table(schema, ss::plexdb_storage::TABLE);
        DynamicArray<Row> table_rows = co_await read_rows(tx, tables, key_of(tables, keyspace, table), 1);
        if (table_rows.length == 0) {
            co_return Optional<Table>{};
        }
        DynamicArray<Row> column_rows  = co_await read_rows(tx, columns, key_of(columns, keyspace, table), 1);
        DynamicArray<Row> dropped_rows = co_await read_rows(tx, builtin_table(schema, ss::dropped_columns::TABLE), key_of(builtin_table(schema, ss::dropped_columns::TABLE), keyspace, table), 1);
        DynamicArray<Row> index_rows   = co_await read_rows(tx, indexes, key_of(indexes, keyspace, table), 1);
        DynamicArray<Row> storage_rows = co_await read_rows(tx, storage, key_of(storage, keyspace, table), 1);
        TableRows         rows{
                    .table   = &table_rows[0],
                    .columns = rows_of_table(column_rows, ss::columns::table_name, table),
                    .dropped = rows_of_table(dropped_rows, ss::dropped_columns::table_name, table),
                    .indexes = rows_of_table(index_rows, ss::indexes::table_name, table),
                    .storage = rows_of_table(storage_rows, ss::plexdb_storage::table_name, table),
        };
        co_return build_table(keyspace, rows, types);
    }

    struct Digest {
        U64 h1 = 0xcbf29ce484222325ULL;
        U64 h2 = 0x100000001b3ULL;
    };

    static void mix(Digest& d, String8 s) {
        for (U64 i = 0; i < s.length; i++) {
            d.h1 = (d.h1 ^ static_cast<U8>(s.data[i])) * 0x100000001b3ULL;
            d.h2 = (d.h2 ^ (d.h1 >> 17)) * 0x9e3779b97f4a7c15ULL;
        }
        d.h1 = (d.h1 ^ 0xff) * 0x100000001b3ULL;
    }

    // @note clients refresh their schema metadata when system.local's schema_version changes, so
    // the digest covers every keyspace, table, column, index and type, in whatever order they are held
    static UUID schema_digest(const Schema& schema) {
        Digest sum{.h1 = 0, .h2 = 0};
        auto   add = [&](const Digest& d) {
            sum.h1 += d.h1;
            sum.h2 += d.h2;
        };
        for (const Keyspace& ks : schema.keyspaces) {
            Digest d;
            mix(d, ks.name);
            mix(d, ks.do_durable_writes ? "durable" : "");
            mix(d, to_str(ks.replication_factor));
            for (const UserType& t : ks.types->types) {
                mix(d, t.name);
                for (U64 i = 0; i < t.udt.field_names.length; i++) {
                    mix(d, t.udt.field_names[i]);
                    mix(d, to_str(t.udt.field_types[i]));
                }
            }
            add(d);
            for (const Table& tbl : ks.tbls) {
                Digest t;
                mix(t, ks.name);
                mix(t, tbl.name);
                mix(t, String8(reinterpret_cast<const char*>(&tbl.id.value[0]), UUID::length));
                mix(t, to_str(tbl.options.default_ttl_ms));
                mix(t, to_str(tbl.options.gc_grace_seconds));
                for (const Column& col : tbl.cols) {
                    mix(t, col.dropped ? String8("") : String8(col.name));
                    mix(t, col.dropped ? AutoString8("") : to_str(col.type));
                }
                for (const Index& idx : tbl.indexes) {
                    mix(t, idx.name);
                    mix(t, tbl.cols[idx.col_idx].name);
                }
                add(t);
            }
        }
        UUID out{};
        for (U64 i = 0; i < 8; i++) {
            out.value[i]     = static_cast<U8>(sum.h1 >> (i * 8));
            out.value[i + 8] = static_cast<U8>(sum.h2 >> (i * 8));
        }
        return out;
    }

    coroutine::Task<Schema> load(pager::ReadHandle tx) {
        Schema            schema    = co_await load_builtin_schema(tx);
        const Table&      keyspaces = builtin_table(schema, ss::keyspaces::TABLE);
        DynamicArray<Row> rows      = co_await read_all(tx, keyspaces);
        for (const Row& row : rows) {
            String8 name = text_of(row[ss::keyspaces::keyspace_name]);
            if (!is_builtin_keyspace(name)) {
                put_keyspace(schema, move(*co_await load_keyspace(tx, schema, name)));
            }
        }
        schema.digest = schema_digest(schema);
        co_return schema;
    }

    coroutine::Task<Schema> refresh(pager::ReadHandle tx, const Schema& base, const Changes& changes) {
        Schema next = base;
        for (const AutoString8& name : changes.keyspaces) {
            Optional<Keyspace> ks = co_await load_keyspace(tx, base, name);
            if (ks.has_value()) {
                put_keyspace(next, move(*ks));
            } else {
                remove_keyspace(next, name);
            }
        }
        for (const auto& [keyspace, table] : changes.tables) {
            bool reloaded = false;
            for (const AutoString8& name : changes.keyspaces) {
                reloaded = reloaded || String8(name) == String8(keyspace);
            }
            Keyspace* current = read_keyspace(next, keyspace).value;
            if (reloaded || current == nullptr) {
                continue;
            }
            Keyspace        ks     = *current;
            Optional<Table> loaded = co_await load_table_of(tx, base, keyspace, ks.types, table);
            if (loaded.has_value()) {
                put_table(ks, move(*loaded));
            } else {
                remove_table(ks, table);
            }
            put_keyspace(next, move(ks));
        }
        next.digest = schema_digest(next);
        co_return next;
    }

    coroutine::Task<Table> load_table(pager::ReadHandle tx, const Schema& schema, String8 keyspace, String8 table) {
        Keyspace* ks = read_keyspace(schema, keyspace).value;
        assert_true(ks != nullptr, "load_table: unknown keyspace");
        Optional<Table> loaded = co_await load_table_of(tx, schema, keyspace, ks->types, table);
        assert_true(loaded.has_value(), "load_table: unknown table");
        co_return move(*loaded);
    }

    // ========================================================================
    // writers
    // ========================================================================
    coroutine::Task<void> put_keyspace(pager::WriteHandle tx, const Schema& schema, String8 name, const KeyspaceOptionsParsed& options) {
        const Table& keyspaces             = builtin_table(schema, ss::keyspaces::TABLE);
        Row          row                   = key_of(keyspaces, name);
        row[ss::keyspaces::durable_writes] = ColumnValue{U8(options.do_durable_writes)};
        AutoString8 factor                 = to_str(options.replication_factor);
        if (options.replication_class == ReplicationClass::NetworkTopologyStrategy) {
            const String8 replication[]     = {"class", "org.apache.cassandra.locator.NetworkTopologyStrategy", "datacenter1", factor};
            row[ss::keyspaces::replication] = text_map({replication, 4});
        } else {
            const String8 replication[]     = {"class", "org.apache.cassandra.locator.SimpleStrategy", "replication_factor", factor};
            row[ss::keyspaces::replication] = text_map({replication, 4});
        }
        co_await put_row(tx, keyspaces, row);
    }

    coroutine::Task<void> drop_keyspace(pager::WriteHandle tx, const Schema& schema, String8 name) {
        for (U16 i = 0; i < spec::TABLE_COUNT; i++) {
            if (cstr(spec::TABLES[i].keyspace) == "system_schema" && !spec::TABLES[i].generated) {
                const Table& tbl = builtin_table(schema, i);
                co_await delete_rows(tx, tbl, key_of(tbl, name));
            }
        }
        // @note IndexInfo is partitioned by keyspace, in a column Cassandra names table_name
        const Table& index_info = builtin_table(schema, spec::system::IndexInfo::TABLE);
        co_await delete_rows(tx, index_info, key_of(index_info, name));
    }

    coroutine::Task<void> create_table(pager::WriteHandle tx, const Schema& schema, const Row& table_row, const DynamicArray<Column>& columns) {
        const Table& tables       = builtin_table(schema, ss::tables::TABLE);
        const Table& column_table = builtin_table(schema, ss::columns::TABLE);
        const Table& storage      = builtin_table(schema, ss::plexdb_storage::TABLE);
        String8      keyspace     = text_of(table_row[ss::tables::keyspace_name]);
        String8      name         = text_of(table_row[ss::tables::table_name]);
        co_await put_row(tx, tables, table_row);
        for (U64 slot = 0; slot < columns.length; slot++) {
            co_await put_row(tx, column_table, describe_column(column_table, keyspace, name, columns[slot]));
            co_await put_storage_slot(tx, storage, keyspace, name, columns[slot].name, slot);
        }
        co_await put_storage_page(tx, storage, keyspace, name, STORAGE_TABLE, "", co_await create_partition_btree(tx));
        co_await put_storage_page(tx, storage, keyspace, name, STORAGE_DELETIONS, "", co_await create_partition_btree(tx));
    }

    coroutine::Task<Row> read_keyspace_row(pager::ReadHandle tx, const Schema& schema, String8 keyspace) {
        const Table&      keyspaces = builtin_table(schema, ss::keyspaces::TABLE);
        DynamicArray<Row> rows      = co_await read_rows(tx, keyspaces, key_of(keyspaces, keyspace));
        co_return rows.length > 0 ? move(rows[0]) : Row{};
    }

    coroutine::Task<Row> read_table_row(pager::ReadHandle tx, const Schema& schema, String8 keyspace, String8 table) {
        const Table&      tables = builtin_table(schema, ss::tables::TABLE);
        DynamicArray<Row> rows   = co_await read_rows(tx, tables, key_of(tables, keyspace, table), 1);
        co_return rows.length > 0 ? move(rows[0]) : Row{};
    }

    coroutine::Task<void> put_table_row(pager::WriteHandle tx, const Schema& schema, const Row& table_row) {
        co_await put_row(tx, builtin_table(schema, ss::tables::TABLE), table_row);
    }

    coroutine::Task<void> drop_table(pager::WriteHandle tx, const Schema& schema, String8 keyspace, String8 table) {
        const Table&      indexes    = builtin_table(schema, ss::indexes::TABLE);
        const Table&      index_info = builtin_table(schema, spec::system::IndexInfo::TABLE);
        DynamicArray<Row> index_rows = co_await read_rows(tx, indexes, key_of(indexes, keyspace, table), 1);
        for (const Row& row : index_rows) {
            co_await delete_rows(tx, index_info, key_of(index_info, keyspace, text_of(row[ss::indexes::index_name])), 1);
        }
        const U16 per_table[] = {ss::tables::TABLE, ss::columns::TABLE, ss::dropped_columns::TABLE, ss::indexes::TABLE, ss::triggers::TABLE, ss::plexdb_storage::TABLE};
        for (U16 i : per_table) {
            const Table& tbl = builtin_table(schema, i);
            co_await delete_rows(tx, tbl, key_of(tbl, keyspace, table), 1);
        }
    }

    coroutine::Task<void> add_column(pager::WriteHandle tx, const Schema& schema, String8 keyspace, String8 table, const Column& column, U64 slot) {
        const Table& columns = builtin_table(schema, ss::columns::TABLE);
        co_await put_row(tx, columns, describe_column(columns, keyspace, table, column));
        co_await put_storage_slot(tx, builtin_table(schema, ss::plexdb_storage::TABLE), keyspace, table, column.name, slot);
    }

    coroutine::Task<void> drop_column(pager::WriteHandle tx, const Schema& schema, String8 keyspace, String8 table, const Column& column, S64 dropped_at_us) {
        const Table& columns = builtin_table(schema, ss::columns::TABLE);
        const Table& dropped = builtin_table(schema, ss::dropped_columns::TABLE);
        co_await delete_rows(tx, columns, key_of(columns, keyspace, table, column.name), 2);
        // @note dropped_time is a timestamp, in milliseconds, as in Cassandra
        Row row                                = key_of(dropped, keyspace, table, column.name);
        row[ss::dropped_columns::dropped_time] = ColumnValue{dropped_at_us / 1000};
        row[ss::dropped_columns::kind]         = ColumnValue{AutoString8(kind_text(column.key_kind, column.is_static))};
        row[ss::dropped_columns::type]         = ColumnValue{to_str(column.type)};
        co_await put_row(tx, dropped, row);
    }

    coroutine::Task<void> rename_column(pager::WriteHandle tx, const Schema& schema, String8 keyspace, const Table& table, U64 slot, String8 new_name) {
        const Table& columns = builtin_table(schema, ss::columns::TABLE);
        const Table& storage = builtin_table(schema, ss::plexdb_storage::TABLE);
        Column       renamed = table.cols[slot];
        co_await delete_rows(tx, columns, key_of(columns, keyspace, String8(table.name), String8(renamed.name)), 2);
        co_await delete_rows(tx, storage, storage_row(storage, keyspace, table.name, STORAGE_COLUMN, renamed.name), 3);
        renamed.name = AutoString8(new_name);
        co_await add_column(tx, schema, keyspace, table.name, renamed, slot);
    }

    static AutoString8 index_target(const Table& table, U64 col_idx, IndexKind kind) {
        AutoString8 column = quote_identifier(table.cols[col_idx].name);
        if (type_matches_tag<type::Basic>(table.cols[col_idx].type.value) && kind == IndexKind::Values) {
            return column;
        }
        static const String8 NAMES[] = {"values", "keys", "entries", "full"};
        return AutoString8(NAMES[static_cast<U8>(kind)]) + "(" + String8(column) + ")";
    }

    coroutine::Task<void> create_index(pager::WriteHandle tx, const Schema& schema, String8 keyspace, const Table& table, String8 name, U64 col_idx, IndexKind kind) {
        const Table& indexes    = builtin_table(schema, ss::indexes::TABLE);
        const Table& index_info = builtin_table(schema, spec::system::IndexInfo::TABLE);
        const Table& storage    = builtin_table(schema, ss::plexdb_storage::TABLE);

        DynamicArray<clustering_compare::ClusteringColumnSpec> key_specs = make_index_key_specs(table, col_idx, kind);
        U64                                                    page      = co_await btree::create_paged(
            tx, ClusteringKeyPolicy{clustering_compare::ClusteringKeyComparator{{key_specs.ptr, key_specs.length}}}, btree::FixedValuePolicy<sizeof(IndexEntry)>{}
        );
        co_await put_storage_page(tx, storage, keyspace, table.name, STORAGE_INDEX, name, page);

        Row           row         = key_of(indexes, keyspace, String8(table.name), name);
        AutoString8   target      = index_target(table, col_idx, kind);
        const String8 options[]   = {"target", target};
        row[ss::indexes::kind]    = ColumnValue{AutoString8("COMPOSITES")};
        row[ss::indexes::options] = text_map({options, 2});
        co_await put_row(tx, indexes, row);
        co_await put_row(tx, index_info, key_of(index_info, keyspace, name));
    }

    coroutine::Task<void> drop_index(pager::WriteHandle tx, const Schema& schema, String8 keyspace, String8 table, String8 name) {
        const Table& indexes    = builtin_table(schema, ss::indexes::TABLE);
        const Table& index_info = builtin_table(schema, spec::system::IndexInfo::TABLE);
        const Table& storage    = builtin_table(schema, ss::plexdb_storage::TABLE);
        co_await delete_rows(tx, indexes, key_of(indexes, keyspace, table, name), 2);
        co_await delete_rows(tx, storage, storage_row(storage, keyspace, table, STORAGE_INDEX, name), 3);
        co_await delete_rows(tx, index_info, key_of(index_info, keyspace, name), 1);
    }

    coroutine::Task<void> put_type(pager::WriteHandle tx, const Schema& schema, String8 keyspace, String8 name, const DynamicArray<AutoString8>& field_names, const DynamicArray<type::Type>& field_types) {
        const Table&                    types = builtin_table(schema, ss::types::TABLE);
        Row                             row   = key_of(types, keyspace, name);
        DynamicArray<NestedColumnValue> names;
        DynamicArray<NestedColumnValue> type_texts;
        for (const AutoString8& field : field_names) {
            push_back(names, nested(field));
        }
        for (const type::Type& field : field_types) {
            push_back(type_texts, NestedColumnValue{ColumnValue{to_str(field)}});
        }
        row[ss::types::field_names] = ColumnValue{move(names)};
        row[ss::types::field_types] = ColumnValue{move(type_texts)};
        co_await put_row(tx, types, row);
    }

    coroutine::Task<void> drop_type(pager::WriteHandle tx, const Schema& schema, String8 keyspace, String8 name) {
        const Table& types = builtin_table(schema, ss::types::TABLE);
        co_await delete_rows(tx, types, key_of(types, keyspace, name), 1);
    }
}
