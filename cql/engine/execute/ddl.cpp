module;
#include <coroutine>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.execute.ddl;

import plexdb.blob;
import plexdb.btree;
import plexdb.btree.types;
import plexdb.os;
import plexdb.os.time;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;
import plexdb.expected;
import plexdb.dynamic.containers;

import cql.column_types;
import cql.engine.storage.indexes;
import cql.engine.storage.io;
import cql.engine.schema.builtin;
import cql.engine.execute.name_resolution;
import cql.engine.storage.partition;
import cql.engine.storage.row_store;
import cql.engine.schema.types;
import cql.language.types;
import cql.log;

using namespace cql::column_types;

namespace cql::engine {
    namespace store = schema::store;
    namespace ss    = schema::builtin::system_schema;

    static Failure config_error(AutoString8 message) {
        return Failure{.kind = FailureKind::ConfigError, .message = move(message)};
    }

    static Failure config_error(String8 message) {
        return config_error(AutoString8(message));
    }

    static Failure syntax_error(AutoString8 message) {
        return Failure{.kind = FailureKind::SyntaxError, .message = move(message)};
    }

    static String8 cstr(const char* s) {
        return String8(s, __builtin_strlen(s));
    }

    // ========================================================================
    // table options
    //   Each WITH option sets the system_schema.tables column of its name; builtin::TABLE_OPTIONS
    //   gives its bounds.
    // ========================================================================
    static Optional<AutoString8> option_text(const OptionValue& v) {
        if (type_matches_tag<AutoString8>(v)) {
            return get<AutoString8>(v);
        }
        if (!type_matches_tag<Literal>(v)) {
            return {};
        }
        const auto& value = get<Literal>(v).value;
        if (type_matches_tag<AutoString8>(value)) {
            return get<AutoString8>(value);
        }
        if (type_matches_tag<S64>(value)) {
            return plexdb::to_str(get<S64>(value));
        }
        if (type_matches_tag<F64>(value)) {
            return AutoString8(fmt("%g", get<F64>(value)));
        }
        if (type_matches_tag<bool>(value)) {
            return AutoString8(get<bool>(value) ? "true" : "false");
        }
        return {};
    }

    static Optional<AutoString8> option_text(const Term& term) {
        if (!type_matches_tag<Literal>(term.value)) {
            return {};
        }
        return option_text(OptionValue{get<Literal>(term.value)});
    }

    static Optional<F64> option_number(const OptionValue& v) {
        if (type_matches_tag<Literal>(v)) {
            const auto& value = get<Literal>(v).value;
            if (type_matches_tag<S64>(value)) {
                return F64(get<S64>(value));
            }
            if (type_matches_tag<F64>(value)) {
                return get<F64>(value);
            }
        }
        Optional<AutoString8> text = option_text(v);
        if (!text || text->length == 0) {
            return {};
        }
        for (U64 i = 0; i < text->length; i++) {
            char c = text->c_str[i];
            if (!((c >= '0' && c <= '9') || c == '.' || c == '-' || c == '+' || c == 'e' || c == 'E')) {
                return {};
            }
        }
        return f64_from_str(*text);
    }

    static bool valid_schema_name(String8 name) {
        bool valid = name.length > 0;
        for (U64 i = 0; i < name.length; i++) {
            char c = name[i];
            valid  = valid && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_');
        }
        return valid;
    }

    // a bound as Cassandra prints it: without a fraction when it is whole
    static AutoString8 bound_text(F64 v) {
        return v == F64(S64(v)) ? plexdb::to_str(S64(v)) : AutoString8(fmt("%g", v));
    }

    static Optional<Failure> check_bounds(const schema::builtin::TableOptionSpec& o, F64 value, String8 text) {
        if (o.has_min && o.min_exclusive && o.has_max && (value <= o.min || value > o.max)) {
            return config_error(AutoString8(cstr(o.name)) + " must be larger than " + bound_text(o.min) + " and less than or equal to " + bound_text(o.max) + " (got " + text + ")");
        }
        if (o.has_min && (o.min_exclusive ? value <= o.min : value < o.min)) {
            return config_error(AutoString8(cstr(o.name)) + " must be greater than " + String8(o.min_exclusive ? "" : "or equal to ") + bound_text(o.min) + " (got " + text + ")");
        }
        if (o.has_max && value > o.max) {
            return config_error(AutoString8(cstr(o.name)) + " must be less than or equal to " + bound_text(o.max) + " (got " + text + ")");
        }
        return {};
    }

    using OptionMap = DynamicTaggedMap<NestedColumnValue, NestedColumnValue>;

    static Optional<String8> sub_option(const OptionMap& options, String8 name) {
        const NestedColumnValue* value = find(options, NestedColumnValue{ColumnValue{AutoString8(name)}});
        return value != nullptr ? Optional<String8>{get<AutoString8>(value->value)} : Optional<String8>{};
    }

    static void insert_default(OptionMap& options, String8 name, String8 value) {
        if (!sub_option(options, name)) {
            insert(options, NestedColumnValue{ColumnValue{AutoString8(name)}}, NestedColumnValue{ColumnValue{AutoString8(value)}});
        }
    }

    // the first sub-option `known` does not name
    static Optional<String8> unknown_sub_option(const OptionMap& options, const DynamicArray<String8>& known) {
        for (const auto& [key, value] : options) {
            if (!contains(known, String8(get<AutoString8>(key.value)))) {
                return String8(get<AutoString8>(key.value));
            }
        }
        return {};
    }

    static Optional<Failure> check_caching(const OptionMap& options) {
        if (Optional<String8> name = unknown_sub_option(options, {"keys", "rows_per_partition"})) {
            return config_error("Invalid caching sub-options ["_as + *name + "]: only 'keys' and 'rows_per_partition' are allowed");
        }
        for (const auto& [key, value] : options) {
            String8     name = get<AutoString8>(key.value);
            AutoString8 text = get<AutoString8>(value.value);
            to_lowercase_inplace(text);
            bool number = name == "rows_per_partition" && text.length > 0;
            for (U64 i = 0; i < text.length; i++) {
                number = number && text.c_str[i] >= '0' && text.c_str[i] <= '9';
            }
            if (text != "all" && text != "none" && !number) {
                String8 allowed = name == "keys" ? "only 'ALL' and 'NONE' are allowed" : "only 'ALL', 'NONE', and integer values are allowed";
                return config_error("Invalid value '"_as + get<AutoString8>(value.value) + "' for caching sub-option '" + name + "': " + allowed);
            }
        }
        return {};
    }

    // the sub-options of a compaction strategy besides those every strategy has; empty if there is no such strategy
    static Optional<DynamicArray<String8>> strategy_sub_options(String8 strategy) {
        if (strategy == "SizeTieredCompactionStrategy") {
            return DynamicArray<String8>{
                "min_sstable_size",
                "bucket_low",
                "bucket_high",
            };
        }
        if (strategy == "LeveledCompactionStrategy") {
            return DynamicArray<String8>{
                "sstable_size_in_mb",
                "fanout_size",
                "single_sstable_uplevel",
            };
        }
        if (strategy == "TimeWindowCompactionStrategy") {
            return DynamicArray<String8>{
                "compaction_window_unit",
                "compaction_window_size",
                "timestamp_resolution",
                "expired_sstable_check_frequency_seconds",
                "unsafe_aggressive_sstable_expiration",
                "min_sstable_size",
                "bucket_low",
                "bucket_high",
            };
        }
        if (strategy == "UnifiedCompactionStrategy") {
            return DynamicArray<String8>{
                "scaling_parameters",
                "target_sstable_size",
                "min_sstable_size",
                "sstable_growth",
                "base_shard_count",
                "overlap_inclusion_method",
                "flush_size_override",
                "max_sstables_to_compact",
                "parallelize_output_shards",
                "expired_sstable_check_frequency_seconds",
                "unsafe_aggressive_sstable_expiration",
            };
        }
        return {};
    }

    static Optional<Failure> check_compaction(const OptionMap& options) {
        Optional<String8> name = sub_option(options, "class");
        if (!name) {
            return config_error("Missing sub-option 'class' for the 'compaction' option.");
        }
        const String8 package  = "org.apache.cassandra.db.compaction.";
        String8       strategy = starts_with(*name, package) ? slice(*name, package.length, name->length) : *name;

        Optional<DynamicArray<String8>> known = strategy_sub_options(strategy);
        if (!known) {
            return config_error("Unable to find compaction strategy class '"_as + *name + "'");
        }
        for (String8 option : {
                 String8("class"),
                 String8("enabled"),
                 String8("log_all"),
                 String8("min_threshold"),
                 String8("max_threshold"),
                 String8("tombstone_threshold"),
                 String8("tombstone_compaction_interval"),
                 String8("unchecked_tombstone_compaction"),
                 String8("only_purge_repaired_tombstones"),
                 String8("provide_overlapping_tombstones"),
             }) {
            push_back(*known, option);
        }
        if (Optional<String8> unknown = unknown_sub_option(options, *known)) {
            return config_error("Properties specified ["_as + *unknown + "] are not understood by " + strategy);
        }
        return {};
    }

    static Optional<Failure> check_compression(const OptionMap& options) {
        // @note the sub-options of every compressor Cassandra ships, and the legacy spellings Scylla accepts
        const DynamicArray<String8> known = {
            "class",
            "chunk_length_in_kb",
            "chunk_length_kb",
            "enabled",
            "min_compress_ratio",
            "crc_check_chance",
            "lz4_compressor_type",
            "lz4_high_compressor_level",
            "compression_level",
            "sstable_compression",
        };
        if (Optional<String8> name = unknown_sub_option(options, known)) {
            return config_error("Unknown compression options ("_as + *name + ")");
        }
        Optional<String8> name = sub_option(options, "class");
        if (!name) {
            return {};
        }
        const String8 compressors[] = {"LZ4Compressor", "SnappyCompressor", "DeflateCompressor", "ZstdCompressor", "NoopCompressor"};
        for (String8 compressor : compressors) {
            if (ends_with(*name, "."_as + compressor)) {
                return {};
            }
        }
        return config_error("Could not create Compression for type "_as + *name);
    }

    // @note the options have no effect here; they are checked to report a mistake as Cassandra does
    static Optional<Failure> check_map_option(String8 option, const OptionMap& options) {
        if (option == "caching") {
            return check_caching(options);
        }
        if (option == "compaction") {
            return check_compaction(options);
        }
        return option == "compression" ? check_compression(options) : Optional<Failure>{};
    }

    static Optional<Failure> set_map_option(const schema::builtin::TableOptionSpec& o, ColumnValue& out, const OptionValue& v) {
        if (!type_matches_tag<MapLiteral>(v)) {
            return syntax_error(AutoString8("Invalid value for property '") + cstr(o.name) + "'. It should be a map.");
        }
        OptionMap m;
        for (const auto& [key_term, value_term] : get<MapLiteral>(v).key_values) {
            Optional<AutoString8> key   = option_text(key_term);
            Optional<AutoString8> value = option_text(value_term);
            if (!key || !value) {
                return syntax_error(AutoString8("Invalid value for property '") + cstr(o.name) + "'");
            }
            if (*key == "class") {
                if (cstr(o.class_package).length > 0 && !find(String8(*value), '.')) {
                    *value = AutoString8(cstr(o.class_package)) + String8(*value);
                }
            }
            insert(m, NestedColumnValue{ColumnValue{move(*key)}}, NestedColumnValue{ColumnValue{move(*value)}});
        }
        if (auto bad = check_map_option(cstr(o.name), m)) {
            return bad;
        }
        if (cstr(o.name) == "caching") {
            for (auto& [key, value] : m) {
                to_uppercase_inplace(get<AutoString8>(value.value));
            }
            insert_default(m, "keys", "ALL");
            insert_default(m, "rows_per_partition", "NONE");
        }
        // @note Cassandra stores an empty compression map as compression disabled
        if (cstr(o.name) == "compression" && length(m) == 0) {
            insert(m, NestedColumnValue{ColumnValue{AutoString8("enabled")}}, NestedColumnValue{ColumnValue{AutoString8("false")}});
        }
        out = ColumnValue{move(m)};
        return {};
    }

    static Optional<Failure> set_table_option(store::Row& row, const schema::Table& tables, bool creating, String8 key, const OptionValue& v) {
        for (const char* obsolete : schema::builtin::OBSOLETE_TABLE_OPTIONS) {
            if (cstr(obsolete) == key) {
                return syntax_error(AutoString8("Unknown property '") + key + "'");
            }
        }
        if (key == "id") {
            if (!creating) {
                return config_error("Cannot alter table id.");
            }
            if (!type_matches_tag<Literal>(v) || !type_matches_tag<UUID>(get<Literal>(v).value)) {
                return config_error("Invalid table id");
            }
            row[ss::tables::id] = ColumnValue{get<UUID>(get<Literal>(v).value)};
            return {};
        }
        const schema::builtin::TableOptionSpec* spec = nullptr;
        for (const schema::builtin::TableOptionSpec& o : schema::builtin::TABLE_OPTIONS) {
            spec = cstr(o.name) == key ? &o : spec;
        }
        if (spec == nullptr) {
            return syntax_error(AutoString8("Unknown property '") + key + "'");
        }
        const type::Type& type = tables.cols[spec->column].type;
        if (!type_matches_tag<type::Basic>(type.value)) {
            return set_map_option(*spec, row[spec->column], v);
        }
        Optional<AutoString8> text = option_text(v);
        if (!text) {
            return syntax_error(AutoString8("Invalid value for property '") + key + "'");
        }
        switch (get<type::Basic>(type.value)) {
            case type::Basic::boolean: {
                if (*text != "true" && *text != "false") {
                    return syntax_error(AutoString8("Invalid boolean value '") + String8(*text) + "' for '" + key + "'");
                }
                row[spec->column] = ColumnValue{U8(*text == "true")};
                return {};
            }
            case type::Basic::double_:
            case type::Basic::int_: {
                Optional<F64> number = option_number(v);
                bool          is_int = get<type::Basic>(type.value) == type::Basic::int_;
                if (!number || (is_int && *number != F64(S64(*number)))) {
                    return syntax_error(AutoString8("Invalid ") + (is_int ? "integer" : "double") + " value '" + String8(*text) + "' for '" + key + "'");
                }
                if (auto bad = check_bounds(*spec, *number, *text)) {
                    return bad;
                }
                row[spec->column] = is_int ? ColumnValue{S32(*number)} : ColumnValue{F64(*number)};
                return {};
            }
            default:
                row[spec->column] = ColumnValue{move(*text)};
                return {};
        }
    }

    // ========================================================================
    // keyspaces
    // ========================================================================
    static Failure keyspace_options_failure(schema::Error error, String8 message) {
        switch (error) {
            case schema::Error::SyntaxOptions:
                return syntax_error(AutoString8(message));
            case schema::Error::InvalidOptions:
                return config_error(AutoString8(message));
            default:
                return server_error(message);
        }
    }

    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime, String8, store::Changes& changes, const CreateKeyspace& stmt) {
        if (schema::is_reserved_keyspace(stmt.name) || schema::read_keyspace(schema, stmt.name).value != nullptr) {
            if (stmt.if_not_exists) {
                co_return Done{};
            }
            if (schema::is_reserved_keyspace(stmt.name)) {
                co_return invalid("System keyspace '"_as + stmt.name + "' is not user-modifiable");
            }
            co_return keyspace_already_exists(stmt.name);
        }
        // @note Cassandra/Scylla allow keyspace names up to 192 chars.
        if (stmt.name.length > 192) {
            co_return invalid("Keyspace name exceeds 192 characters");
        }
        auto options = schema::parse_keyspace_options(stmt.options);
        if (options.error != schema::Error::None) {
            co_return keyspace_options_failure(options.error, options.message);
        }
        co_await store::put_keyspace(tx, schema, stmt.name, options.value);
        store::mark_keyspace(changes, stmt.name);
        co_return schema_changed(SchemaChangeType::Created, SchemaChangeTarget::Keyspace, stmt.name);
    }

    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime, String8, store::Changes& changes, const AlterKeyspace& stmt) {
        if (schema::is_reserved_keyspace(stmt.keyspace)) {
            co_return system_keyspace_unauthorized(stmt.keyspace);
        }
        schema::Keyspace* ks = schema::read_keyspace(schema, stmt.keyspace).value;
        if (ks == nullptr) {
            if (stmt.if_exists) {
                co_return Done{};
            }
            co_return keyspace_not_found(stmt.keyspace);
        }

        // ALTER KEYSPACE must give a replication option besides the class.
        for (const auto& [key, value] : stmt.options.identifier_values) {
            if (key != "replication" || !type_matches_tag<MapLiteral>(value)) {
                continue;
            }
            U64 non_class_count = 0;
            for (const auto& kv : get<MapLiteral>(value).key_values) {
                Optional<AutoString8> name = option_text(kv.first);
                non_class_count += name && *name != "class" ? 1 : 0;
            }
            if (non_class_count == 0) {
                co_return config_error("ALTER KEYSPACE requires at least one replication option");
            }
        }

        schema::KeyspaceOptionsParsed current{
            .replication_class  = ks->replication_class,
            .replication_factor = ks->replication_factor,
            .do_durable_writes  = ks->do_durable_writes,
        };
        auto options = schema::parse_keyspace_options(stmt.options, current);
        if (options.error != schema::Error::None) {
            co_return keyspace_options_failure(options.error, options.message);
        }
        co_await store::put_keyspace(tx, schema, stmt.keyspace, options.value);
        store::mark_keyspace(changes, stmt.keyspace);
        co_return schema_changed(SchemaChangeType::Updated, SchemaChangeTarget::Keyspace, stmt.keyspace);
    }

    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime, String8, store::Changes& changes, const DropKeyspace& stmt) {
        if (schema::is_reserved_keyspace(stmt.keyspace)) {
            co_return system_keyspace_unauthorized(stmt.keyspace);
        }
        if (schema::read_keyspace(schema, stmt.keyspace).value == nullptr) {
            if (stmt.if_exists) {
                co_return Done{};
            }
            co_return keyspace_not_found(stmt.keyspace);
        }
        co_await store::drop_keyspace(tx, schema, stmt.keyspace);
        store::mark_keyspace(changes, stmt.keyspace);
        co_return schema_changed(SchemaChangeType::Dropped, SchemaChangeTarget::Keyspace, stmt.keyspace, "");
    }

    // ========================================================================
    // tables
    // ========================================================================
    static bool ast_is_basic(const type::ast::Type& t, type::Basic basic) {
        return type_matches_tag<type::Basic>(t.value) && get<type::Basic>(t.value) == basic;
    }

    static bool ast_contains_basic(const type::ast::Type& t, type::Basic basic) {
        return visit(t.value, [&](const auto& v) -> bool {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, type::Basic>) {
                return v == basic;
            } else if constexpr (SameAs<T, type::ast::ListAst> || SameAs<T, type::ast::VectorAst>) {
                return ast_contains_basic(v.element, basic);
            } else if constexpr (SameAs<T, type::ast::SetAst>) {
                return ast_contains_basic(v.key, basic);
            } else if constexpr (SameAs<T, type::ast::MapAst>) {
                return ast_contains_basic(v.key, basic) || ast_contains_basic(v.value, basic);
            } else if constexpr (SameAs<T, type::ast::TupleAst>) {
                for (const auto& e : v.elements) {
                    if (ast_contains_basic(e, basic)) {
                        return true;
                    }
                }
                return false;
            } else {
                static_assert(SameAs<T, type::ast::UdtRef>, "unhandled ast::Type variant");
                return false;
            }
        });
    }

    static Optional<Failure> duplicate_name_failure(const DynamicArray<ColumnDefinition>& definitions) {
        for (U64 i = 0; i < definitions.length; i++) {
            for (U64 j = i + 1; j < definitions.length; j++) {
                if (definitions[i].name.identifier == definitions[j].name.identifier) {
                    return invalid("Multiple definition of identifier "_as + definitions[i].name.identifier);
                }
            }
        }
        return {};
    }

    struct PrimaryKeyDefs {
        DynamicArray<U64> partition; // indices into column_definitions, in key order
        DynamicArray<U64> clustering;
    };

    static Optional<U64> position_in(const DynamicArray<U64>& defs, U64 def) {
        for (U64 i = 0; i < defs.length; i++) {
            if (defs[i] == def) {
                return i;
            }
        }
        return {};
    }

    static Expected<PrimaryKeyDefs, Failure> primary_key_defs(const CreateTable& create) {
        PrimaryKeyDefs keys{};
        for (U64 i = 0; i < create.column_definitions.length; i++) {
            if (create.column_definitions[i].primary_key) {
                push_back(keys.partition, i);
            }
        }
        if (keys.partition.length > 1 || (keys.partition.length == 1 && create.primary_key)) {
            return Unexpected{invalid("Multiple PRIMARY KEYs specified")};
        }
        if (keys.partition.length == 1) {
            return keys;
        }
        if (!create.primary_key) {
            return Unexpected{invalid("No PRIMARY KEY specified (exactly one required)")};
        }

        Optional<Failure> failure;
        auto              add = [&](DynamicArray<U64>& columns, String8 name) {
            Optional<U64> def;
            for (U64 i = 0; i < create.column_definitions.length; i++) {
                if (create.column_definitions[i].name.identifier == name) {
                    def = i;
                }
            }
            AutoString8 where = "PRIMARY KEY clause for table '"_as + create.name.table_name + "'";
            if (!def) {
                failure = invalid("Unknown column '"_as + name + "' referenced in " + where);
            } else if (position_in(keys.partition, *def) || position_in(keys.clustering, *def)) {
                failure = invalid("Duplicate column '"_as + name + "' in " + where);
            } else {
                push_back(columns, *def);
            }
        };
        const auto& partition_key = create.primary_key->partition_key.column_or_columns;
        if (type_matches_tag<ColumnName>(partition_key)) {
            add(keys.partition, get<ColumnName>(partition_key).identifier);
        } else {
            for (const ColumnName& name : get<DynamicArray<ColumnName>>(partition_key)) {
                add(keys.partition, name.identifier);
            }
        }
        for (const ColumnName& name : create.primary_key->clustering_columns) {
            add(keys.clustering, name.identifier);
        }
        if (failure) {
            return Unexpected{move(*failure)};
        }
        return keys;
    }

    static bool ast_is_non_frozen_collection(const type::ast::Type& t) {
        return visit(t.value, [](const auto& v) {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, type::ast::ListAst> || SameAs<T, type::ast::SetAst> || SameAs<T, type::ast::MapAst>) {
                return !v.frozen;
            } else {
                return false;
            }
        });
    }

    static bool ast_is_non_frozen_udt(const type::ast::Type& t) {
        return type_matches_tag<type::ast::UdtRef>(t.value) && !get<type::ast::UdtRef>(t.value).frozen;
    }

    static bool non_frozen_udt_with_collection(const type::Type& t) {
        if (!type_matches_tag<type::UdtRef>(t.value) || get<type::UdtRef>(t.value).frozen) {
            return false;
        }
        for (const type::Type& f : get<type::UdtRef>(t.value).udt->field_types) {
            if (type::is_collection(f) && type::is_multi_cell(f)) {
                return true;
            }
        }
        return false;
    }

    // Rejects a key, counter or static column Cassandra rejects, or one the engine cannot store.
    static Optional<Failure> check_columns(const CreateTable& create, String8 ks_name, const PrimaryKeyDefs& keys) {
        bool any_counter = false, any_non_counter = false;
        for (U64 i = 0; i < create.column_definitions.length; i++) {
            const ColumnDefinition& def    = create.column_definitions[i];
            bool                    is_key = position_in(keys.partition, i) || position_in(keys.clustering, i);
            // @note a type that is invalid in itself is reported before its use as a key; user types
            // resolve later, against the keyspace
            if (auto type = schema::resolve_type_ast(static_cast<const schema::UserTypes*>(nullptr), ks_name, def.type); type.error == schema::Error::InvalidOptions) {
                return invalid(AutoString8(type.message));
            }
            if (is_key && ast_is_basic(def.type, type::Basic::counter)) {
                return invalid("counter type is not supported for PRIMARY KEY column '"_as + String8(def.name.identifier) + "'");
            }
            if (is_key && ast_contains_basic(def.type, type::Basic::duration)) {
                return invalid("duration type is not supported for PRIMARY KEY column '"_as + String8(def.name.identifier) + "'");
            }
            if (is_key && ast_is_non_frozen_collection(def.type)) {
                return invalid("Invalid non-frozen collection type for PRIMARY KEY component "_as + String8(def.name.identifier));
            }
            if (is_key && ast_is_non_frozen_udt(def.type)) {
                return invalid("Invalid non-frozen user-defined type for PRIMARY KEY component "_as + String8(def.name.identifier));
            }
            if (!ast_is_basic(def.type, type::Basic::counter) && ast_contains_basic(def.type, type::Basic::counter)) {
                return invalid("Counters are not allowed inside collections");
            }
            if (def.mask) {
                return invalid("MASK is not supported");
            }
            if (def._static && keys.clustering.length == 0) {
                return invalid("static columns require at least one clustering column");
            }
            if (def._static && is_key) {
                return invalid("primary key columns cannot be static");
            }
            if (!is_key) {
                any_counter     = any_counter || ast_is_basic(def.type, type::Basic::counter);
                any_non_counter = any_non_counter || !ast_is_basic(def.type, type::Basic::counter);
            }
        }
        if (any_counter && any_non_counter) {
            return invalid("Cannot mix counter and non counter columns in the same table");
        }
        return {};
    }

    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime, String8 current_keyspace, store::Changes& changes, const CreateTable& stmt) {
        String8          ks_name  = statement_keyspace(stmt.name.keyspace_name, current_keyspace);
        ResolvedKeyspace resolved = resolve_keyspace(schema, ks_name, Access::Write);
        if (resolved.failure) {
            co_return move(*resolved.failure);
        }
        schema::Keyspace* ks = resolved.keyspace;
        if (!valid_schema_name(stmt.name.table_name)) {
            co_return invalid(AutoString8(ks_name) + "." + String8(stmt.name.table_name) + ": Table name must not be empty or not contain non-alphanumeric-underscore characters (got \"" + String8(stmt.name.table_name) + "\")");
        }
        if (schema::read_table(*ks, stmt.name.table_name).value != nullptr) {
            if (stmt.if_not_exists) {
                co_return Done{};
            }
            co_return table_already_exists(ks_name, stmt.name.table_name);
        }

        if (auto bad = duplicate_name_failure(stmt.column_definitions)) {
            co_return move(*bad);
        }
        auto keys = primary_key_defs(stmt);
        if (!keys) {
            co_return move(keys.error());
        }
        if (auto bad = check_columns(stmt, ks_name, *keys)) {
            co_return move(*bad);
        }

        DynamicArray<Sort> orders;
        resize(orders, keys->clustering.length);
        for (Sort& order : orders) {
            order = Sort::ASC;
        }
        store::Row row = store::new_table_row(schema, ks_name, stmt.name.table_name, store::new_table_id());
        for (const auto& option : stmt.options.value) {
            Optional<Failure> bad = visit(option, [&](const auto& o) -> Optional<Failure> {
                using O = RemoveCVRef<decltype(o)>;
                if constexpr (SameAs<O, CreateTable::CompactStorage>) {
                    log::schema_info("ignoring COMPACT STORAGE (single-node no-op)");
                    return {};
                } else if constexpr (SameAs<O, CreateTable::ClusteringOrder>) {
                    // @note a prefix of the clustering columns, in their order
                    auto clustering_name = [&](U64 i) -> String8 {
                        return stmt.column_definitions[keys->clustering[i]].name.identifier;
                    };
                    auto is_listed = [&](String8 name) {
                        for (const auto& co : o.column_orders) {
                            if (String8(co.column.identifier) == name) {
                                return true;
                            }
                        }
                        return false;
                    };
                    for (const auto& co : o.column_orders) {
                        bool clustering = false;
                        for (U64 i = 0; i < orders.length; i++) {
                            clustering = clustering || clustering_name(i) == String8(co.column.identifier);
                        }
                        if (!clustering) {
                            return invalid("Only clustering key columns can be defined in CLUSTERING ORDER directive: ["_as + co.column.identifier + "] are not clustering columns");
                        }
                    }
                    if (o.column_orders.length > orders.length) {
                        return invalid("Duplicate column in CLUSTERING ORDER directive");
                    }
                    for (U64 i = 0; i < o.column_orders.length; i++) {
                        String8 expected = clustering_name(i);
                        if (expected != String8(o.column_orders[i].column.identifier)) {
                            if (!is_listed(expected)) {
                                return invalid("Missing CLUSTERING ORDER for column "_as + expected);
                            }
                            return invalid(
                                "The order of columns in the CLUSTERING ORDER directive must match that of the clustering columns ("_as + expected + " must appear before " + o.column_orders[i].column.identifier + ")"
                            );
                        }
                        orders[i] = o.column_orders[i].sort;
                    }
                    return {};
                } else {
                    return set_table_option(row, store::builtin_table(schema, ss::tables::TABLE), true, o.first, o.second);
                }
            });
            if (bad) {
                co_return move(*bad);
            }
        }

        DynamicArray<type::Type> types;
        reserve(types, stmt.column_definitions.length);
        for (U64 i = 0; i < stmt.column_definitions.length; i++) {
            const ColumnDefinition& def  = stmt.column_definitions[i];
            auto                    type = schema::resolve_type_ast(&*ks->types, ks_name, def.type);
            if (type.error != schema::Error::None) {
                co_return invalid(AutoString8(type.message));
            }
            if ((position_in(keys->partition, i) || position_in(keys->clustering, i)) && type::contains_duration(type.value)) {
                co_return invalid("duration type is not supported for PRIMARY KEY column '"_as + String8(def.name.identifier) + "'");
            }
            if (non_frozen_udt_with_collection(type.value)) {
                co_return invalid("Non-frozen UDTs with nested non-frozen collections are not supported for column "_as + String8(def.name.identifier));
            }
            push_back(types, move(type.value));
        }
        DynamicArray<schema::Column> columns;
        for (U64 i = 0; i < stmt.column_definitions.length; i++) {
            const ColumnDefinition& def = stmt.column_definitions[i];
            schema::Column          col{.is_static = def._static, .name = AutoString8(def.name.identifier), .type = move(types[i])};
            if (auto p = position_in(keys->partition, i)) {
                col.key_kind     = schema::KeyKind::PartitionKey;
                col.key_position = static_cast<U16>(*p);
            } else if (auto c = position_in(keys->clustering, i)) {
                col.key_kind         = schema::KeyKind::ClusteringKey;
                col.key_position     = static_cast<U16>(*c);
                col.clustering_order = orders[*c];
            }
            push_back(columns, move(col));
        }
        co_await store::create_table(tx, schema, row, columns);
        store::mark_table(changes, ks_name, stmt.name.table_name);
        co_return schema_changed(SchemaChangeType::Created, SchemaChangeTarget::Table, ks_name, stmt.name.table_name);
    }

    static Optional<Failure> index_on_column(const schema::Table& tbl, String8 column) {
        for (const schema::Index& idx : tbl.indexes) {
            if (String8(tbl.cols[idx.col_idx].name) == column) {
                return invalid(AutoString8("Cannot drop column ") + column + " because it has dependent secondary indexes (" + String8(idx.name) + ")");
            }
        }
        return {};
    }

    static coroutine::Task<ExecutionResult> add_columns(const schema::Schema& schema, pager::WriteHandle tx, String8 ks_name, const schema::Table& tbl, const AlterTable::AddColumnInstruction& instr, store::Changes& changes) {
        if (auto bad = duplicate_name_failure(instr.column_definitions)) {
            co_return move(*bad);
        }
        U64 slot = tbl.cols.length;
        for (const ColumnDefinition& def : instr.column_definitions) {
            auto type = schema::resolve_type_ast(&*tbl.types, ks_name, def.type);
            if (type.error != schema::Error::None) {
                co_return Failure{.kind = FailureKind::Invalid, .message = AutoString8(type.message), .keyspace = AutoString8(ks_name)};
            }
            if (non_frozen_udt_with_collection(type.value)) {
                co_return invalid("Non-frozen UDTs with nested non-frozen collections are not supported for column "_as + String8(def.name.identifier));
            }
            if (schema::find_column(tbl, def.name.identifier)) {
                if (instr.if_not_exists) {
                    continue;
                }
                co_return invalid("Column with name '"_as + def.name.identifier + "' already exists");
            }
            if (def._static && !schema::has_clustering_keys(tbl)) {
                co_return invalid("Static columns are only useful (and thus allowed) if the table has at least one clustering column");
            }
            bool counter_table = false;
            for (const schema::Column& col : tbl.cols) {
                counter_table = counter_table || (!col.dropped && col.key_kind == schema::KeyKind::None && type::is_counter(col.type));
            }
            bool counter_column = ast_is_basic(def.type, type::Basic::counter);
            if (counter_table != counter_column) {
                String8 kind  = counter_column ? "counter" : "non counter";
                String8 other = counter_column ? "non counter" : "counter";
                co_return config_error("Cannot have a "_as + kind + " column (\"" + def.name.identifier + "\") in a " + other + " table");
            }
            // @note a re-added column takes its old slot back, so its cells written after the drop reappear
            Optional<U64> dropped;
            for (U64 ci = 0; ci < tbl.cols.length; ci++) {
                if (tbl.cols[ci].dropped && String8(tbl.cols[ci].name) == String8(def.name.identifier)) {
                    dropped = ci;
                }
            }
            if (dropped && (tbl.cols[*dropped].type != type.value || tbl.cols[*dropped].is_static != def._static)) {
                if (instr.if_not_exists) {
                    continue;
                }
                AutoString8 column = "'"_as + def.name.identifier + "' of type ";
                co_return invalid("Cannot add a column "_as + column + plexdb::to_str(type.value) + ", incompatible with previously dropped column " + column + plexdb::to_str(tbl.cols[*dropped].type));
            }
            co_await store::add_column(tx, schema, ks_name, tbl.name, schema::Column{.is_static = def._static, .name = AutoString8(def.name.identifier), .type = move(type.value)}, dropped ? *dropped : slot++);
        }
        store::mark_table(changes, ks_name, tbl.name);
        co_return schema_changed(SchemaChangeType::Updated, SchemaChangeTarget::Table, ks_name, tbl.name);
    }

    static schema::Table with_columns_dropped(const schema::Table& tbl, const DynamicArray<U64>& doomed, S64 dropped_at_us) {
        schema::TableDescriptor desc = schema::descriptor_of(tbl);
        for (U64 ci : doomed) {
            desc.cols[ci].dropped       = true;
            desc.cols[ci].dropped_at_us = dropped_at_us;
        }
        return schema::make_table(move(desc));
    }

    static coroutine::Task<ExecutionResult> drop_columns(const schema::Schema& schema, pager::WriteHandle tx, WriteTime time, String8 ks_name, const schema::Table& tbl, const AlterTable::DropColumnInstruction& instr, store::Changes& changes) {
        // Every column is checked before any is dropped, so a rejected statement changes nothing.
        DynamicArray<U64> doomed;
        for (const ColumnName& name : instr.columns) {
            Optional<U64> col = schema::find_column(tbl, name.identifier);
            if (!col) {
                if (instr.if_exists) {
                    continue;
                }
                co_return invalid("Column "_as + name.identifier + " was not found in table '" + ks_name + "." + tbl.name + "'");
            }
            if (tbl.cols[*col].key_kind != schema::KeyKind::None) {
                co_return invalid(AutoString8("Cannot drop PRIMARY KEY column ") + String8(name.identifier));
            }
            if (auto bad = index_on_column(tbl, name.identifier)) {
                co_return move(*bad);
            }
            push_back(doomed, *col);
        }
        S64 dropped_at_us = instr.timestamp_us ? *instr.timestamp_us : time.timestamp_us;
        for (U64 ci : doomed) {
            co_await store::drop_column(tx, schema, ks_name, tbl.name, tbl.cols[ci], dropped_at_us);
        }
        schema::Table dropped = with_columns_dropped(tbl, doomed, dropped_at_us);
        co_await purge_dropped_cells(tx, &dropped, time.now_ms);
        store::mark_table(changes, ks_name, tbl.name);
        co_return schema_changed(SchemaChangeType::Updated, SchemaChangeTarget::Table, ks_name, tbl.name);
    }

    static coroutine::Task<ExecutionResult> rename_columns(const schema::Schema& schema, pager::WriteHandle tx, String8 ks_name, const schema::Table& tbl, const AlterTable::RenameColumnInstruction& instr, store::Changes& changes) {
        AutoString8 qualified = AutoString8(ks_name) + "." + String8(tbl.name);
        for (const auto& [from, to] : instr.old_to_new_columns) {
            Optional<U64> col = schema::find_column(tbl, from.identifier);
            if (!col) {
                if (instr.if_exists) {
                    continue;
                }
                co_return invalid(AutoString8("Cannot rename unknown column ") + String8(from.identifier) + " in table " + String8(qualified));
            }
            if (schema::find_column(tbl, to.identifier)) {
                co_return invalid(AutoString8("Cannot rename column ") + String8(from.identifier) + " to " + String8(to.identifier) + " in table " + String8(qualified) + "; another column of that name already exist");
            }
            if (tbl.cols[*col].key_kind == schema::KeyKind::None) {
                co_return invalid(AutoString8("Cannot rename non PRIMARY KEY column ") + String8(from.identifier));
            }
            for (const schema::Index& idx : tbl.indexes) {
                if (idx.col_idx == *col) {
                    co_return invalid(AutoString8("Cannot rename column ") + String8(from.identifier) + " because it has dependent secondary indexes (" + String8(idx.name) + ")");
                }
            }
            co_await store::rename_column(tx, schema, ks_name, tbl, *col, to.identifier);
        }
        store::mark_table(changes, ks_name, tbl.name);
        co_return schema_changed(SchemaChangeType::Updated, SchemaChangeTarget::Table, ks_name, tbl.name);
    }

    static coroutine::Task<ExecutionResult> alter_options(const schema::Schema& schema, pager::WriteHandle tx, String8 ks_name, const schema::Table& tbl, const Options& options, store::Changes& changes) {
        store::Row row = co_await store::read_table_row(tx, schema, ks_name, tbl.name);
        for (const auto& [key, value] : options.identifier_values) {
            if (auto bad = set_table_option(row, store::builtin_table(schema, ss::tables::TABLE), false, key, value)) {
                co_return move(*bad);
            }
        }
        co_await store::put_table_row(tx, schema, row);
        store::mark_table(changes, ks_name, tbl.name);
        co_return schema_changed(SchemaChangeType::Updated, SchemaChangeTarget::Table, ks_name, tbl.name);
    }

    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime time, String8 current_keyspace, store::Changes& changes, const AlterTable& stmt) {
        ResolvedTable resolved = resolve_table(schema, stmt.table, current_keyspace, Access::Write);
        if (resolved.failure) {
            if (stmt.if_exists && resolved.not_found) {
                co_return Done{};
            }
            co_return move(*resolved.failure);
        }
        String8              ks_name = resolved.keyspace_name;
        const schema::Table& tbl     = *resolved.table;
        co_return co_await visit(stmt.alter_table_instruction, [&](const auto& instr) -> coroutine::Task<ExecutionResult> {
            using I = RemoveCVRef<decltype(instr)>;
            if constexpr (SameAs<I, AlterTable::AddColumnInstruction>) {
                co_return co_await add_columns(schema, tx, ks_name, tbl, instr, changes);
            } else if constexpr (SameAs<I, AlterTable::DropColumnInstruction>) {
                co_return co_await drop_columns(schema, tx, time, ks_name, tbl, instr, changes);
            } else if constexpr (SameAs<I, AlterTable::RenameColumnInstruction>) {
                co_return co_await rename_columns(schema, tx, ks_name, tbl, instr, changes);
            } else if constexpr (SameAs<I, AlterTable::AlterColumnInstruction>) {
                co_return invalid("ALTER TABLE ... ALTER is not supported");
            } else {
                static_assert(SameAs<I, Options>, "unhandled ALTER TABLE instruction");
                co_return co_await alter_options(schema, tx, ks_name, tbl, instr, changes);
            }
        });
    }

    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime, String8 current_keyspace, store::Changes& changes, const DropTable& stmt) {
        ResolvedTable resolved = resolve_table(schema, stmt.table, current_keyspace, Access::Write);
        if (resolved.failure) {
            if (stmt.if_exists && resolved.not_found) {
                co_return Done{};
            }
            co_return move(*resolved.failure);
        }
        co_await store::drop_table(tx, schema, resolved.keyspace_name, stmt.table.table_name);
        store::mark_table(changes, resolved.keyspace_name, stmt.table.table_name);
        co_return schema_changed(SchemaChangeType::Dropped, SchemaChangeTarget::Table, resolved.keyspace_name, stmt.table.table_name);
    }

    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime, String8 current_keyspace, store::Changes&, const TruncateTable& stmt) {
        ResolvedTable resolved = resolve_table(schema, stmt.table, current_keyspace, Access::Write);
        if (resolved.failure) {
            co_return move(*resolved.failure);
        }
        auto partitions = schema::partition_btree(*resolved.table, tx);
        co_await btree::truncate(partitions);
        if (resolved.table->deletions_page != 0) {
            auto deletions = schema::deletions_btree(*resolved.table, tx);
            co_await btree::truncate(deletions);
        }
        for (const schema::Index& idx : resolved.table->indexes) {
            auto entries = schema::index_btree(idx, tx);
            co_await btree::truncate(entries);
        }
        co_return Done{};
    }

    // ========================================================================
    // secondary indexes
    // ========================================================================
    static const char* index_kind_name(schema::IndexKind kind) {
        switch (kind) {
            case schema::IndexKind::Values:
                return "values";
            case schema::IndexKind::Keys:
                return "keys";
            case schema::IndexKind::Entries:
                return "entries";
            case schema::IndexKind::Full:
                return "full";
        }
        return "values";
    }

    // why a column cannot take an index of `selector` (none for a plain `CREATE INDEX ON t (c)`)
    static Optional<AutoString8> index_target_error(const schema::Table& tbl, U64 col_idx, Optional<schema::IndexKind> selector) {
        const schema::Column& col  = tbl.cols[col_idx];
        const type::Type&     type = col.type;
        if (col.key_kind == schema::KeyKind::PartitionKey && tbl.partition_key_col_indices.length == 1) {
            return "Cannot create secondary index on the only partition key column "_as + col.name;
        }
        for (const auto& other : tbl.cols) {
            if (!other.dropped && type::is_counter(other.type)) {
                return "Secondary indexes are not supported on counter tables"_as;
            }
        }
        if (type == type::create_basic(type::Basic::duration)) {
            return "Secondary indexes are not supported on duration columns"_as;
        }
        bool is_collection = type::is_collection(type);
        if (type::contains_duration(type)) {
            const char* kind_name = "UDTs";
            if (is_collection) {
                kind_name = "collections";
            } else if (type_matches_tag<type::Tuple>(type.value)) {
                kind_name = "tuples";
            }
            return fmt("Secondary indexes are not supported on %s containing durations", kind_name);
        }
        if (type_matches_tag<type::UdtRef>(type.value) && type::is_multi_cell(type)) {
            return "Cannot create index on non-frozen UDT column "_as + col.name;
        }
        if (!is_collection) {
            if (selector) {
                return fmt(
                    "Cannot create %s() index on %s. Non-collection columns only support simple indexes",
                    index_kind_name(*selector), col.name.c_str
                );
            }
            return {};
        }
        bool              frozen = !type::is_multi_cell(type);
        schema::IndexKind kind   = selector ? *selector : schema::IndexKind::Values;
        if (frozen && kind != schema::IndexKind::Full) {
            return fmt(
                "Cannot create %s() index on frozen column %s. Frozen collections only support full() indexes",
                index_kind_name(kind), col.name.c_str
            );
        }
        if (!frozen && kind == schema::IndexKind::Full) {
            return "full() indexes can only be created on frozen collections"_as;
        }
        if ((kind == schema::IndexKind::Keys || kind == schema::IndexKind::Entries) && !type_matches_tag<type::Map>(type.value)) {
            return fmt("Cannot create index on %s of column %s with non-map type", index_kind_name(kind), col.name.c_str);
        }
        return {};
    }

    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime, String8 current_keyspace, store::Changes& changes, const CreateIndex& stmt) {
        ResolvedTable resolved = resolve_table(schema, stmt.table, current_keyspace, Access::Write);
        if (resolved.failure) {
            co_return move(*resolved.failure);
        }
        String8              ks_name = resolved.keyspace_name;
        const schema::Table& tbl     = *resolved.table;

        Optional<U64> col_idx = schema::find_column(tbl, stmt.column_name);
        if (!col_idx) {
            co_return invalid("column not found");
        }
        schema::IndexKind kind = schema::IndexKind::Values;
        if (stmt.selector) {
            String8 sel(*stmt.selector);
            if (sel == "values") {
                kind = schema::IndexKind::Values;
            } else if (sel == "keys") {
                kind = schema::IndexKind::Keys;
            } else if (sel == "entries") {
                kind = schema::IndexKind::Entries;
            } else if (sel == "full") {
                kind = schema::IndexKind::Full;
            } else {
                co_return invalid("Unsupported index selector function");
            }
        }

        if (Optional<AutoString8> error = index_target_error(tbl, *col_idx, stmt.selector ? Optional<schema::IndexKind>(kind) : Optional<schema::IndexKind>{})) {
            co_return invalid(move(*error));
        }
        if (!schema::index_key_kind_supported(tbl.cols[*col_idx].type, kind)) {
            co_return invalid("Indexing this column type is not supported");
        }

        auto name_taken = [&](String8 name) {
            for (schema::Table& other : resolved.keyspace->tbls) {
                if (schema::read_index(other, name).error == schema::Error::None) {
                    return true;
                }
            }
            return false;
        };
        AutoString8 index_name = stmt.index_name ? AutoString8(*stmt.index_name) : AutoString8(stmt.table.table_name) + "_" + String8(stmt.column_name) + "_idx";
        // @note a generated name takes the first free numeric suffix, as Cassandra's does
        if (!stmt.index_name) {
            AutoString8 base = index_name;
            for (U64 n = 1; name_taken(index_name); n++) {
                index_name = fmt("%s_%llu", base.c_str, (unsigned long long)n);
            }
        }
        for (const schema::Index& existing : tbl.indexes) {
            if (existing.col_idx == *col_idx && existing.kind == kind && !name_taken(index_name)) {
                if (stmt.if_not_exists) {
                    co_return Done{};
                }
                co_return invalid("Index "_as + index_name + " is a duplicate of existing index " + existing.name);
            }
        }
        // @note index names are unique within a keyspace
        for (schema::Table& other : resolved.keyspace->tbls) {
            if (schema::read_index(other, index_name).error == schema::Error::None) {
                if (stmt.if_not_exists) {
                    co_return Done{};
                }
                co_return invalid("Index '"_as + index_name + "' already exists");
            }
        }

        co_await store::create_index(tx, schema, ks_name, tbl, index_name, *col_idx, kind);
        schema::Table updated = co_await store::load_table(tx, schema, ks_name, tbl.name);
        const U64*    index   = find(updated.indexes_by_name, String8(index_name));
        if (Optional<AutoString8> error = co_await backfill_index(tx, &updated, updated.indexes[*index], max_stored_key_bytes(tx))) {
            co_return invalid(move(*error));
        }
        store::mark_table(changes, ks_name, tbl.name);
        co_return schema_changed(SchemaChangeType::Updated, SchemaChangeTarget::Table, ks_name, stmt.table.table_name);
    }

    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime, String8 current_keyspace, store::Changes& changes, const DropIndex& stmt) {
        String8          ks_name  = statement_keyspace(stmt.index_name.keyspace_name, current_keyspace);
        ResolvedKeyspace resolved = resolve_keyspace(schema, ks_name, Access::Write);
        if (resolved.failure) {
            if (stmt.if_exists && resolved.not_found) {
                co_return Done{};
            }
            co_return move(*resolved.failure);
        }
        // @note DROP INDEX <name> doesn't say which table; scan every table in the keyspace.
        String8              idx_name(stmt.index_name.table_name);
        const schema::Table* found = nullptr;
        for (schema::Table& tbl : resolved.keyspace->tbls) {
            if (schema::read_index(tbl, idx_name).error == schema::Error::None) {
                found = &tbl;
                break;
            }
        }
        if (found == nullptr) {
            if (stmt.if_exists) {
                co_return Done{};
            }
            co_return invalid("Index '"_as + idx_name + "' could not be found in any of the tables of keyspace '" + ks_name + "'");
        }
        co_await store::drop_index(tx, schema, ks_name, found->name, idx_name);
        store::mark_table(changes, ks_name, found->name);
        co_return schema_changed(SchemaChangeType::Updated, SchemaChangeTarget::Table, ks_name, found->name);
    }

    // ========================================================================
    // user-defined types
    //   A type change reloads its whole keyspace: column types point at its types.
    // ========================================================================
    static Failure type_failure(String8 ks_name, AutoString8 message) {
        return Failure{.kind = FailureKind::Invalid, .message = move(message), .keyspace = AutoString8(ks_name)};
    }

    static Failure type_failure(String8 ks_name, String8 message) {
        return type_failure(ks_name, AutoString8(message));
    }

    static schema::Result<type::Type> resolve_field_type(const schema::Keyspace& ks, String8 ks_name, const type::ast::Type& ast) {
        schema::Result<type::Type> type = schema::resolve_type_ast(&*ks.types, ks_name, ast);
        if (type.error == schema::Error::None && type_matches_tag<type::UdtRef>(type.value.value) && !get<type::UdtRef>(type.value.value).frozen) {
            return {{}, schema::Error::InvalidOptions, "A user type cannot contain non-frozen UDTs"};
        }
        return type;
    }

    // names Cassandra keeps for types it may add
    static bool is_reserved_type_name(String8 name) {
        const String8 reserved[] = {"byte", "complex", "enum", "date", "interval", "macaddr", "bitstring"};
        for (String8 r : reserved) {
            if (r == name) {
                return true;
            }
        }
        return false;
    }

    static AutoString8 type_name(String8 ks_name, String8 name) {
        return AutoString8("Type ") + ks_name + "." + name;
    }

    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime, String8 current_keyspace, store::Changes& changes, const CreateType& stmt) {
        String8          ks_name  = statement_keyspace(stmt.name.keyspace_name, current_keyspace);
        ResolvedKeyspace resolved = resolve_keyspace(schema, ks_name, Access::Write);
        if (resolved.failure) {
            co_return move(*resolved.failure);
        }
        schema::Keyspace* ks = resolved.keyspace;
        if (schema::read_udt(*ks, stmt.name.table_name).value != nullptr) {
            if (stmt.if_not_exists) {
                co_return Done{};
            }
            co_return type_failure(ks_name, "A user type with name '"_as + stmt.name.table_name + "' already exists");
        }
        if (is_reserved_type_name(stmt.name.table_name)) {
            co_return syntax_error("Invalid (reserved) user type name "_as + stmt.name.table_name);
        }
        if (stmt.fields.length == 0) {
            co_return type_failure(ks_name, "user-defined type must have at least one field");
        }
        DynamicArray<AutoString8> field_names;
        DynamicArray<type::Type>  field_types;
        for (const auto& fd : stmt.fields) {
            for (const AutoString8& seen : field_names) {
                if (seen == fd.name.identifier) {
                    co_return type_failure(ks_name, AutoString8("Duplicate field name ") + String8(fd.name.identifier) + " in type " + String8(stmt.name.table_name));
                }
            }
            if (ast_contains_basic(fd.type, type::Basic::counter)) {
                co_return type_failure(ks_name, "A user type cannot contain counters");
            }
            auto type = resolve_field_type(*ks, ks_name, fd.type);
            if (type.error != schema::Error::None) {
                co_return type_failure(ks_name, AutoString8(type.message));
            }
            push_back(field_names, AutoString8(fd.name.identifier));
            push_back(field_types, move(type.value));
        }
        co_await store::put_type(tx, schema, ks_name, stmt.name.table_name, field_names, field_types);
        store::mark_keyspace(changes, ks_name);
        co_return schema_changed(SchemaChangeType::Created, SchemaChangeTarget::Type, ks_name, stmt.name.table_name);
    }

    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime, String8 current_keyspace, store::Changes& changes, const AlterType& stmt) {
        String8          ks_name  = statement_keyspace(stmt.name.keyspace_name, current_keyspace);
        ResolvedKeyspace resolved = resolve_keyspace(schema, ks_name, Access::Write);
        if (resolved.failure) {
            co_return move(*resolved.failure);
        }
        schema::Keyspace* ks  = resolved.keyspace;
        type::UDT*        udt = schema::read_udt(*ks, stmt.name.table_name).value;
        if (udt == nullptr) {
            co_return type_failure(ks_name, type_name(ks_name, stmt.name.table_name) + " does not exist");
        }
        DynamicArray<AutoString8> field_names;
        DynamicArray<type::Type>  field_types;
        for (U64 i = 0; i < udt->field_names.length; i++) {
            push_back(field_names, AutoString8(udt->field_names[i]));
            push_back(field_types, udt->field_types[i]);
        }
        if (type_matches_tag<AlterType::AddFieldInstruction>(stmt.instruction)) {
            for (const schema::Table& tbl : ks->tbls) {
                for (const schema::Column& col : tbl.cols) {
                    if (!col.dropped && col.key_kind == schema::KeyKind::PartitionKey && schema::type_references_udt(col.type, udt)) {
                        co_return type_failure(
                            ks_name,
                            "Cannot add new field to type "_as + ks_name + "." + String8(stmt.name.table_name) + " because it is used in the partition key column " + col.name + " of table " + ks_name + "." + tbl.name
                        );
                    }
                }
            }
            for (const auto& fd : get<AlterType::AddFieldInstruction>(stmt.instruction).fields) {
                for (const AutoString8& seen : field_names) {
                    if (seen == fd.name.identifier) {
                        co_return type_failure(ks_name, AutoString8("Cannot add new field ") + String8(fd.name.identifier) + " to type " + String8(stmt.name.table_name) + ": a field of the same name already exists");
                    }
                }
                if (ast_contains_basic(fd.type, type::Basic::counter)) {
                    co_return type_failure(ks_name, "A user type cannot contain counters");
                }
                auto type = resolve_field_type(*ks, ks_name, fd.type);
                if (type.error != schema::Error::None) {
                    co_return type_failure(ks_name, AutoString8(type.message));
                }
                if (schema::type_references_udt(type.value, udt)) {
                    co_return type_failure(
                        ks_name,
                        "Cannot add new field "_as + String8(fd.name.identifier) + " of type " + plexdb::to_str(type.value) + " to user type " + ks_name + "." + String8(stmt.name.table_name) + " as it would create a circular reference"
                    );
                }
                push_back(field_names, AutoString8(fd.name.identifier));
                push_back(field_types, move(type.value));
            }
        } else {
            for (const auto& [from, to] : get<AlterType::RenameFieldInstruction>(stmt.instruction).old_to_new_fields) {
                bool renamed = false;
                for (AutoString8& name : field_names) {
                    if (!renamed && name == from.identifier) {
                        name    = AutoString8(to.identifier);
                        renamed = true;
                    }
                }
                if (!renamed) {
                    co_return type_failure(ks_name, AutoString8("Unknown field ") + String8(from.identifier) + " in user type " + String8(stmt.name.table_name));
                }
            }
        }
        co_await store::put_type(tx, schema, ks_name, stmt.name.table_name, field_names, field_types);
        store::mark_keyspace(changes, ks_name);
        co_return schema_changed(SchemaChangeType::Updated, SchemaChangeTarget::Type, ks_name, stmt.name.table_name);
    }

    coroutine::Task<ExecutionResult> execute_ddl(const schema::Schema& schema, pager::WriteHandle tx, WriteTime, String8 current_keyspace, store::Changes& changes, const DropType& stmt) {
        String8          ks_name  = statement_keyspace(stmt.name.keyspace_name, current_keyspace);
        ResolvedKeyspace resolved = resolve_keyspace(schema, ks_name, Access::Write);
        if (resolved.failure) {
            if (stmt.if_exists && resolved.not_found) {
                co_return Done{};
            }
            co_return move(*resolved.failure);
        }
        schema::Keyspace* ks = resolved.keyspace;
        if (schema::read_udt(*ks, stmt.name.table_name).value == nullptr) {
            if (stmt.if_exists) {
                co_return Done{};
            }
            co_return type_failure(ks_name, type_name(ks_name, stmt.name.table_name) + " does not exist");
        }
        if (schema::find_udt_dependents(*ks, stmt.name.table_name).length > 0) {
            co_return type_failure(ks_name, "Cannot drop user type currently in use");
        }
        co_await store::drop_type(tx, schema, ks_name, stmt.name.table_name);
        store::mark_keyspace(changes, ks_name);
        co_return schema_changed(SchemaChangeType::Dropped, SchemaChangeTarget::Type, ks_name, stmt.name.table_name);
    }
}
