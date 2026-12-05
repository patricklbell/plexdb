module;
#include <coroutine>
#include <cstring>
#include <plexdb/support/tracy/tracy.hpp>

module cql.engine.ddl;

import plexdb.blob;
import plexdb.btree;
import plexdb.btree.types;
import plexdb.os;

import cql.column_types;
import cql.engine.indexes;
import cql.engine.io;
import cql.engine.lookup;
import cql.engine.rows;
import cql.engine.schema.types;
import cql.engine.types;
import cql.log;

using namespace cql::column_types;

namespace cql::engine {
    // After a regular column is dropped, rewrites every row without its cells. A row that was
    // only alive through dropped cells (no marker, no other regular cell) is deleted.
    static coroutine::Task<void> compact_after_column_drop(pager::Tx tx, schema::Table* tbl) {
        const bool have_indexes = tbl->indexes.length > 0;

        struct PartitionRef {
            DynamicArray<U8>       key;
            schema::PartitionEntry entry;
        };
        auto                       partition_tree = schema::partition_btree(*tbl, tx);
        DynamicArray<PartitionRef> partitions;
        {
            auto it  = co_await btree::begin<schema::PartitionEntry>(partition_tree);
            auto end = btree::end<schema::PartitionEntry>(partition_tree);
            while (it != end) {
                auto         key = it.key();
                PartitionRef ref{.key = {}, .entry = *it};
                resize(ref.key, U64(key.length));
                os::memory_copy(ref.key.ptr, key.ptr, key.length);
                push_back(partitions, move(ref));
                co_await it.advance();
            }
        }

        for (const PartitionRef& part : partitions) {
            auto part_key = TArrayView<const U8, U16>(part.key.ptr, static_cast<U16>(part.key.length));
            if (!schema::has_clustering_keys(*tbl)) {
                DynamicArray<ColumnValue>                cv;
                DynamicArray<bool>                       present;
                DynamicArray<Optional<io::CellMetadata>> cell_meta;
                io::RowMetadata                          meta{};
                co_await read_row_into(tx, tbl, part.entry.data_page, part.entry.static_page, cv, present, &meta, &cell_meta);
                Optional<io::RowMetadata> new_meta = recompute_row_metadata(tbl, present, cell_meta, existing_marker(meta, true));
                if (new_meta) {
                    co_await write_row_blob(tx, tbl, cv, present, cell_meta, *new_meta, part.entry.data_page);
                    continue;
                }
                blob::BlobDynamicPaged row_blob;
                co_await blob::load(row_blob, tx, part.entry.data_page);
                co_await blob::remove(row_blob);
                co_await btree::remove(partition_tree, part_key);
                co_await clear_indexes_for_deleted_row(tx, tbl, part_key, NO_CK_BYTES, have_indexes, cv, present);
                continue;
            }

            schema::ClusteringBTree ck_btree{
                tx, part.entry.data_page,
                schema::make_clustering_key_policy(*tbl), btree::FixedValuePolicy<sizeof(U64)>{}
            };
            struct RowRef {
                DynamicArray<U8> key;
                U64              page;
            };
            DynamicArray<RowRef> rows;
            {
                auto it  = co_await btree::begin<U64>(ck_btree);
                auto end = btree::end<U64>(ck_btree);
                while (it != end) {
                    auto   key = it.key();
                    RowRef ref{.key = {}, .page = *it};
                    resize(ref.key, U64(key.length));
                    os::memory_copy(ref.key.ptr, key.ptr, key.length);
                    push_back(rows, move(ref));
                    co_await it.advance();
                }
            }
            bool removed_any = false;
            for (const RowRef& row : rows) {
                auto                                     ck_v = TArrayView<const U8, U16>(row.key.ptr, static_cast<U16>(row.key.length));
                DynamicArray<ColumnValue>                cv;
                DynamicArray<bool>                       present;
                DynamicArray<Optional<io::CellMetadata>> cell_meta;
                io::RowMetadata                          meta{};
                co_await read_row_into(tx, tbl, row.page, part.entry.static_page, cv, present, &meta, &cell_meta, ck_v);
                Optional<io::RowMetadata> new_meta = recompute_row_metadata(tbl, present, cell_meta, existing_marker(meta, true));
                if (new_meta) {
                    co_await write_row_blob(tx, tbl, cv, present, cell_meta, *new_meta, row.page);
                    continue;
                }
                blob::BlobDynamicPaged row_blob;
                co_await blob::load(row_blob, tx, row.page);
                co_await blob::remove(row_blob);
                co_await btree::remove(ck_btree, ck_v);
                co_await clear_indexes_for_deleted_row(tx, tbl, part_key, ck_v, have_indexes, cv, present);
                removed_any = true;
            }
            if (removed_any) {
                co_await remove_partition_if_empty(tx, tbl, part_key, part.entry);
            }
        }
    }

    // ========================================================================
    // keyspaces
    // ========================================================================
    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::Tx, String8, const CreateKeyspace& stmt) {
        if (is_system_keyspace(stmt.name)) {
            if (stmt.if_not_exists) {
                co_return Done{};
            }
            co_return create_keyspace_already_exists(stmt.name);
        }

        // @note Cassandra/Scylla allow keyspace names up to 192 chars.
        if (stmt.name.length > 192) {
            co_return Failure{
                .status  = ExecutionStatus::Invalid,
                .message = AutoString8("Keyspace name exceeds 192 characters"),
            };
        }

        if (auto existing = schema::read_keyspace(schema, stmt.name).value; existing != nullptr) {
            if (stmt.if_not_exists) {
                co_return Done{};
            }
            co_return create_keyspace_already_exists(stmt.name);
        }

        auto ks_res = co_await schema::create_keyspace(schema, stmt);
        if (ks_res.value == nullptr) {
            if (ks_res.error == schema::Error::SyntaxOptions) {
                co_return Failure{
                    .status  = ExecutionStatus::SyntaxError,
                    .message = AutoString8(ks_res.message),
                };
            }
            if (ks_res.error == schema::Error::InvalidOptions) {
                co_return Failure{
                    .status  = ExecutionStatus::ConfigError,
                    .message = AutoString8(ks_res.message),
                };
            }
            co_return create_server_error("Failed to create keyspace");
        }

        co_return schema_changed(SchemaChangeType::Created, SchemaChangeTarget::Keyspace, stmt.name);
    }

    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::Tx, String8, const AlterKeyspace& stmt) {
        if (is_system_keyspace(stmt.keyspace)) {
            co_return create_system_keyspace_invalid();
        }

        auto ks = schema::read_keyspace(schema, stmt.keyspace).value;
        if (ks == nullptr) {
            if (stmt.if_exists) {
                co_return Done{};
            }
            co_return create_keyspace_not_found(stmt.keyspace);
        }

        if (auto vr = schema::parse_keyspace_options(stmt.options); vr.error != schema::Error::None) {
            co_return Failure{
                .status  = (vr.error == schema::Error::SyntaxOptions) ? ExecutionStatus::SyntaxError : ExecutionStatus::ConfigError,
                .message = AutoString8(vr.message),
            };
        }

        // ALTER KEYSPACE must specify at least one replication option when changing
        // strategy. CREATE allows defaults, but ALTER requires explicit options for
        // SimpleStrategy (replication_factor) and NetworkTopologyStrategy (any DC).
        for (const auto& opt : stmt.options.identifier_values) {
            if (opt.first != "replication") {
                continue;
            }
            if (!type_matches_tag<MapLiteral>(opt.second)) {
                continue;
            }
            const auto& m               = get<MapLiteral>(opt.second);
            U64         non_class_count = 0;
            for (const auto& [kt, vt] : m.key_values) {
                if (!type_matches_tag<Literal>(kt.value)) {
                    continue;
                }
                const auto& kc = get<Literal>(kt.value);
                if (!type_matches_tag<AutoString8>(kc.value)) {
                    continue;
                }
                if (get<AutoString8>(kc.value) != "class") {
                    non_class_count++;
                }
            }
            if (non_class_count == 0) {
                co_return Failure{
                    .status  = ExecutionStatus::ConfigError,
                    .message = AutoString8("ALTER KEYSPACE requires at least one replication option"),
                };
            }
        }

        for (const auto& opt : stmt.options.identifier_values) {
            String8 key = opt.first;
            if (key == "replication" || key == "durable_writes") {
                // multi-node: replication strategy/factor and commit-log durability
                log::native_info("ignoring keyspace option (single-node no-op)");
            } else {
                log::native_info("warning: unknown keyspace option, ignoring");
            }
        }

        co_return schema_changed(SchemaChangeType::Updated, SchemaChangeTarget::Keyspace, stmt.keyspace);
    }

    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::Tx, String8, const DropKeyspace& stmt) {
        if (is_system_keyspace(stmt.keyspace)) {
            co_return create_system_keyspace_invalid();
        }

        auto ks = schema::read_keyspace(schema, stmt.keyspace).value;
        if (ks == nullptr) {
            if (stmt.if_exists) {
                co_return Done{};
            }
            co_return create_keyspace_not_found(stmt.keyspace);
        }

        co_await schema::delete_keyspace(schema, stmt.keyspace);

        co_return schema_changed(SchemaChangeType::Dropped, SchemaChangeTarget::Keyspace, stmt.keyspace, "");
    }

    // ========================================================================
    // tables
    // ========================================================================
    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::Tx, String8 current_keyspace, const CreateTable& stmt) {
        String8 ks_name = resolve_ks_name(stmt.name.keyspace_name, current_keyspace);
        auto    ksr     = resolve_ks(schema, ks_name);
        if (ksr.error) {
            co_return move(*ksr.error);
        }
        auto ks = ksr.ks;

        if (auto existing = schema::read_table(*ks, stmt.name.table_name); existing.value != nullptr) {
            if (stmt.if_not_exists) {
                co_return Done{};
            }
            co_return create_table_already_exists(ks_name, stmt.name.table_name);
        }

        for (U64 i = 0; i < stmt.column_definitions.length; i++) {
            for (U64 j = i + 1; j < stmt.column_definitions.length; j++) {
                if (stmt.column_definitions[i].name.identifier == stmt.column_definitions[j].name.identifier) {
                    co_return Failure{
                        .status  = ExecutionStatus::Invalid,
                        .message = AutoString8("Multiple definition of identifier ") + AutoString8(stmt.column_definitions[i].name.identifier),
                    };
                }
            }
        }

        auto tbl_res = co_await schema::create_table(schema, *ks, stmt);
        if (tbl_res.value == nullptr) {
            if (tbl_res.error == schema::Error::SyntaxOptions) {
                co_return Failure{
                    .status  = ExecutionStatus::SyntaxError,
                    .message = AutoString8(tbl_res.message),
                };
            }
            if (tbl_res.error == schema::Error::InvalidOptions) {
                co_return Failure{
                    .status  = ExecutionStatus::Invalid,
                    .message = AutoString8(tbl_res.message),
                };
            }
            if (tbl_res.error == schema::Error::MissingPrimaryKey) {
                co_return Failure{
                    .status  = ExecutionStatus::Invalid,
                    .message = AutoString8("No PRIMARY KEY specified (exactly one required)"),
                };
            }
            co_return create_server_error("Failed to create table");
        }

        co_return schema_changed(SchemaChangeType::Created, SchemaChangeTarget::Table, ks_name, stmt.name.table_name);
    }

    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::Tx tx, String8 current_keyspace, const AlterTable& stmt) {
        String8 ks_name = resolve_ks_name(stmt.table.keyspace_name, current_keyspace);
        auto    ksr     = resolve_ks(schema, ks_name);
        if (ksr.error) {
            if (stmt.if_exists && ksr.not_found) {
                co_return Done{};
            }
            co_return move(*ksr.error);
        }
        auto ks = ksr.ks;

        auto tbl = schema::read_table(*ks, stmt.table.table_name).value;
        if (tbl == nullptr) {
            if (stmt.if_exists) {
                co_return Done{};
            }
            co_return create_table_not_found(ks_name, stmt.table.table_name);
        }

        co_return co_await visit(stmt.alter_table_instruction, [tx, &schema, tbl, &ks_name, &stmt](const auto& instr) -> coroutine::Task<ExecutionResult> {
            using I = RemoveCVRef<decltype(instr)>;
            if constexpr (SameAs<I, AlterTable::AddColumnInstruction>) {
                for (const auto& col_def : instr.column_definitions) {
                    auto resolved = schema::resolve_type_ast(schema, ks_name, col_def.type);
                    if (resolved.error != schema::Error::None) {
                        co_return Failure{
                            .status   = ExecutionStatus::Invalid,
                            .message  = AutoString8(resolved.message),
                            .keyspace = AutoString8(ks_name),
                        };
                    }
                    auto existing = schema::read_column(*tbl, col_def.name.identifier);
                    if (existing.error == schema::Error::None) {
                        if (instr.if_not_exists) {
                            continue;
                        }
                        co_return Failure{.status = ExecutionStatus::Invalid, .message = AutoString8("Column already exists")};
                    }
                    bool found_tombstoned = false;
                    for (const auto& col : tbl->cols) {
                        if (col.tombstone && col.name == col_def.name.identifier) {
                            found_tombstoned = true;
                            bool same_type   = col.type == resolved.value;
                            bool same_static = col.is_static == col_def._static;
                            if (!same_type || !same_static) {
                                if (instr.if_not_exists) {
                                    goto next_col;
                                }
                                co_return Failure{.status = ExecutionStatus::Invalid, .message = AutoString8("Cannot re-add previously dropped column")};
                            }
                            break;
                        }
                    }
                    if (found_tombstoned && instr.if_not_exists) {
                        goto next_col;
                    }
                    if (auto res = co_await schema::create_column(schema, *tbl, String8{col_def.name.identifier.c_str, col_def.name.identifier.length}, move(resolved.value), col_def._static); res.error != schema::Error::None) {
                        co_return create_server_error("Failed to add column");
                    }
                next_col:;
                }
                co_return schema_changed(SchemaChangeType::Updated, SchemaChangeTarget::Table, ks_name, stmt.table.table_name);
            } else if constexpr (SameAs<I, AlterTable::DropColumnInstruction>) {
                // Validate every column before dropping any, so a rejected statement changes nothing.
                for (const auto& col_name : instr.columns) {
                    auto col_res = schema::read_column(*tbl, col_name.identifier);
                    if (col_res.error != schema::Error::None) {
                        if (instr.if_exists) {
                            continue;
                        }
                        co_return Failure{.status = ExecutionStatus::Invalid, .message = AutoString8("Column does not exist")};
                    }
                    Failure rejected{.status = ExecutionStatus::Invalid};
                    if (col_res.value->key_kind != schema::KeyKind::None) {
                        rejected.message = AutoString8("Cannot drop PRIMARY KEY part ") + String8(col_name.identifier);
                    }
                    for (const auto& idx : tbl->indexes) {
                        if (!idx.tombstone && String8(tbl->cols[idx.col_idx].name) == String8(col_name.identifier)) {
                            rejected.message = AutoString8("Cannot drop column ") + String8(col_name.identifier) + " because it has dependent secondary indexes (" + idx.name + ")";
                        }
                    }
                    if (rejected.message.length > 0) {
                        co_return rejected;
                    }
                }
                bool dropped_regular = false;
                for (const auto& col_name : instr.columns) {
                    auto col_res = schema::read_column(*tbl, col_name.identifier);
                    if (col_res.error != schema::Error::None) {
                        continue;
                    }
                    dropped_regular = dropped_regular || !col_res.value->is_static;
                    co_await schema::delete_column(schema, *tbl, col_name.identifier);
                }
                if (dropped_regular) {
                    co_await compact_after_column_drop(tx, tbl);
                }
                co_return schema_changed(SchemaChangeType::Updated, SchemaChangeTarget::Table, ks_name, stmt.table.table_name);
            } else if constexpr (SameAs<I, AlterTable::RenameColumnInstruction>) {
                co_return Failure{.status = ExecutionStatus::Invalid, .message = AutoString8("ALTER TABLE ... RENAME is not supported")};
            } else if constexpr (SameAs<I, AlterTable::AlterColumnInstruction>) {
                co_return Failure{.status = ExecutionStatus::Invalid, .message = AutoString8("ALTER TABLE ... ALTER is not supported")};
            } else if constexpr (SameAs<I, Options>) {
                // Wrap loose Options in a TableOptions AST node so we can reuse schema::parse_table_options
                CreateTable::TableOptions wrapped{};
                for (const auto& opt : instr.identifier_values) {
                    push_back(wrapped.value, decltype(wrapped.value)::Element{opt});
                }
                auto popts = schema::parse_table_options(wrapped);
                if (popts.error != schema::Error::None) {
                    co_return Failure{
                        .status  = ExecutionStatus::SyntaxError,
                        .message = AutoString8(popts.message),
                    };
                }
                // Merge: start with current options, overwrite only those mentioned in WITH.
                schema::TableOptions merged = tbl->options;
                for (const auto& opt : instr.identifier_values) {
                    String8 key = opt.first;
                    if (key == "default_time_to_live") {
                        merged.default_ttl_ms = popts.value.options.default_ttl_ms;
                    } else if (key == "gc_grace_seconds") {
                        merged.gc_grace_seconds = popts.value.options.gc_grace_seconds;
                    } else if (key == "min_index_interval") {
                        merged.min_index_interval = popts.value.options.min_index_interval;
                    } else if (key == "max_index_interval") {
                        merged.max_index_interval = popts.value.options.max_index_interval;
                    } else if (key == "memtable_flush_period_in_ms") {
                        merged.memtable_flush_period_in_ms = popts.value.options.memtable_flush_period_in_ms;
                    }
                }
                co_await schema::set_table_options(schema, *tbl, merged);
                co_return schema_changed(SchemaChangeType::Updated, SchemaChangeTarget::Table, ks_name, stmt.table.table_name);
            } else {
                static_assert(!SameAs<I, I>);
                co_return ExecutionResult{};
            }
        });
    }

    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::Tx, String8 current_keyspace, const DropTable& stmt) {
        String8 ks_name = resolve_ks_name(stmt.table.keyspace_name, current_keyspace);
        auto    ksr     = resolve_ks(schema, ks_name);
        if (ksr.error) {
            if (stmt.if_exists && ksr.not_found) {
                co_return Done{};
            }
            co_return move(*ksr.error);
        }
        auto ks = ksr.ks;

        if ((co_await schema::delete_table(schema, *ks, stmt.table.table_name)).error != schema::Error::None) {
            if (stmt.if_exists) {
                co_return Done{};
            }
            co_return create_table_not_found(ks_name, stmt.table.table_name);
        }

        co_return schema_changed(SchemaChangeType::Dropped, SchemaChangeTarget::Table, ks_name, stmt.table.table_name);
    }

    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::Tx tx, String8 current_keyspace, const TruncateTable& stmt) {
        String8 ks_name = resolve_ks_name(stmt.table.keyspace_name, current_keyspace);
        auto    ksr     = resolve_ks(schema, ks_name);
        if (ksr.error) {
            co_return move(*ksr.error);
        }
        auto ks = ksr.ks;

        auto tbl = schema::read_table(*ks, stmt.table.table_name).value;
        if (tbl == nullptr) {
            co_return create_table_not_found(ks_name, stmt.table.table_name);
        }

        auto partitions = schema::partition_btree(*tbl, tx);
        co_await btree::truncate(partitions);

        co_return Done{};
    }

    // ========================================================================
    // secondary indexes
    // ========================================================================
    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::Tx tx, String8 current_keyspace, const CreateIndex& stmt) {
        String8 ks_name = resolve_ks_name(stmt.table.keyspace_name, current_keyspace);
        auto    ksr     = resolve_ks(schema, ks_name);
        if (ksr.error) {
            co_return move(*ksr.error);
        }
        auto ks  = ksr.ks;
        auto tbl = schema::read_table(*ks, stmt.table.table_name).value;
        if (tbl == nullptr) {
            co_return create_table_not_found(ks_name, stmt.table.table_name);
        }

        Optional<U64> col_idx = schema::find_column(*tbl, stmt.column_name);
        if (!col_idx) {
            co_return Failure{.status = ExecutionStatus::Invalid, .message = AutoString8("column not found")};
        }
        const auto& col_type = tbl->cols[*col_idx].type.value;

        schema::IndexKind kind = schema::IndexKind::Values;
        if (stmt.selector) {
            String8 sel(stmt.selector->c_str, stmt.selector->length);
            if (sel == "values") {
                kind = schema::IndexKind::Values;
            } else if (sel == "keys") {
                kind = schema::IndexKind::Keys;
            } else if (sel == "entries") {
                kind = schema::IndexKind::Entries;
            } else if (sel == "full") {
                kind = schema::IndexKind::Full;
            } else {
                co_return Failure{.status = ExecutionStatus::Invalid, .message = AutoString8("Unsupported index selector function")};
            }
        }

        if (type_matches_tag<type::Basic>(col_type)) {
            if (stmt.selector) {
                co_return Failure{.status = ExecutionStatus::Invalid, .message = AutoString8("Selector function on non-collection column")};
            }
        } else if (type_matches_tag<type::List>(col_type) || type_matches_tag<type::Set>(col_type)) {
            if (kind == schema::IndexKind::Keys || kind == schema::IndexKind::Entries) {
                co_return Failure{.status = ExecutionStatus::Invalid, .message = AutoString8("Cannot create keys() or entries() index on a list/set column")};
            }
            const auto& el = type_matches_tag<type::List>(col_type)
                               ? get<type::List>(col_type).element
                               : get<type::Set>(col_type).key;
            if (!type_matches_tag<type::Basic>(el.value)) {
                co_return Failure{.status = ExecutionStatus::Invalid, .message = AutoString8("Cannot index collection of complex element type")};
            }
        } else if (type_matches_tag<type::Map>(col_type)) {
            // @note Cassandra/Scylla default plain `CREATE INDEX ON map_col` to values(map_col).
            const auto& m = get<type::Map>(col_type);
            if (!type_matches_tag<type::Basic>(m.key.value) || !type_matches_tag<type::Basic>(m.value.value)) {
                co_return Failure{.status = ExecutionStatus::Invalid, .message = AutoString8("Cannot index map with complex key or value type")};
            }
        } else {
            co_return Failure{.status = ExecutionStatus::Invalid, .message = AutoString8("Cannot create index on column of this type")};
        }
        if (tbl->cols[*col_idx].key_kind == schema::KeyKind::PartitionKey && tbl->partition_key_col_indices.length == 1) {
            co_return Failure{.status = ExecutionStatus::Invalid, .message = AutoString8("cannot create secondary index on the only partition key column")};
        }

        AutoString8 index_name;
        if (stmt.index_name) {
            index_name = *stmt.index_name;
        } else {
            index_name = AutoString8(stmt.table.table_name);
            append(index_name, "_");
            append(index_name, stmt.column_name);
            append(index_name, "_idx");
        }

        if (schema::read_index(*tbl, index_name).error == schema::Error::None) {
            if (stmt.if_not_exists) {
                co_return Done{};
            }
            co_return Failure{.status = ExecutionStatus::AlreadyExists, .message = AutoString8("index already exists")};
        }

        auto res = co_await schema::create_index(schema, *tbl, *col_idx, index_name, kind);
        if (res.error == schema::Error::InvalidOptions) {
            co_return Failure{
                .status  = ExecutionStatus::Invalid,
                .message = AutoString8(res.message),
            };
        }
        if (res.error != schema::Error::None) {
            co_return create_server_error("failed to create index");
        }
        co_await backfill_index(tx, tbl, *res.value);

        co_return schema_changed(SchemaChangeType::Updated, SchemaChangeTarget::Table, ks_name, stmt.table.table_name);
    }

    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::Tx, String8 current_keyspace, const DropIndex& stmt) {
        String8 ks_name = resolve_ks_name(stmt.index_name.keyspace_name, current_keyspace);
        auto    ksr     = resolve_ks(schema, ks_name);
        if (ksr.error) {
            if (stmt.if_exists && ksr.not_found) {
                co_return Done{};
            }
            co_return move(*ksr.error);
        }
        auto ks = ksr.ks;

        // @note DROP INDEX <name> doesn't say which table; scan every table in the keyspace.
        String8        idx_name_str(stmt.index_name.table_name.c_str, stmt.index_name.table_name.length);
        schema::Table* found_tbl = nullptr;
        for (auto& tbl : ks->tbls) {
            if (!tbl.tombstone) {
                if (schema::read_index(tbl, idx_name_str).error == schema::Error::None) {
                    found_tbl = &tbl;
                    break;
                }
            }
        }
        if (found_tbl == nullptr) {
            if (stmt.if_exists) {
                co_return Done{};
            }
            co_return Failure{.status = ExecutionStatus::Invalid, .message = AutoString8("index not found")};
        }
        co_await schema::delete_index(schema, *found_tbl, idx_name_str);
        co_return schema_changed(SchemaChangeType::Updated, SchemaChangeTarget::Table, ks_name, found_tbl->name);
    }

    // ========================================================================
    // user-defined types
    // ========================================================================
    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::Tx, String8 current_keyspace, const CreateType& stmt) {
        String8 ks_name = resolve_ks_name(stmt.name.keyspace_name, current_keyspace);
        auto    ksr     = resolve_ks(schema, ks_name);
        if (ksr.error) {
            co_return move(*ksr.error);
        }
        auto ks = ksr.ks;
        if (schema::read_udt(*ks, stmt.name.table_name).value != nullptr) {
            if (stmt.if_not_exists) {
                co_return Done{};
            }
            co_return Failure{
                .status   = ExecutionStatus::AlreadyExists,
                .message  = AutoString8("Type ") + AutoString8(ks_name) + "." + AutoString8(stmt.name.table_name) + " already exists",
                .keyspace = AutoString8(ks_name),
            };
        }

        DynamicArray<AutoString8> field_names;
        DynamicArray<type::Type>  field_types;
        for (const auto& fd : stmt.fields) {
            auto resolved = schema::resolve_type_ast(schema, ks_name, fd.type);
            if (resolved.error != schema::Error::None) {
                co_return Failure{
                    .status   = ExecutionStatus::Invalid,
                    .message  = AutoString8(resolved.message),
                    .keyspace = AutoString8(ks_name),
                };
            }
            push_back(field_names, AutoString8(fd.name.identifier));
            push_back(field_types, move(resolved.value));
        }
        auto res = co_await schema::create_udt(schema, *ks, stmt.name.table_name, move(field_names), move(field_types));
        if (res.error != schema::Error::None) {
            co_return Failure{
                .status   = ExecutionStatus::Invalid,
                .message  = AutoString8(res.message),
                .keyspace = AutoString8(ks_name),
            };
        }
        co_return schema_changed(SchemaChangeType::Created, SchemaChangeTarget::Type, ks_name, stmt.name.table_name);
    }

    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::Tx, String8 current_keyspace, const AlterType& stmt) {
        String8 ks_name = resolve_ks_name(stmt.name.keyspace_name, current_keyspace);
        auto    ksr     = resolve_ks(schema, ks_name);
        if (ksr.error) {
            co_return move(*ksr.error);
        }
        auto ks = ksr.ks;
        if (schema::read_udt(*ks, stmt.name.table_name).value == nullptr) {
            co_return Failure{
                .status   = ExecutionStatus::Invalid,
                .message  = AutoString8("Type ") + AutoString8(ks_name) + "." + AutoString8(stmt.name.table_name) + " does not exist",
                .keyspace = AutoString8(ks_name),
            };
        }
        if (type_matches_tag<AlterType::AddFieldInstruction>(stmt.instruction)) {
            const auto& ins = get<AlterType::AddFieldInstruction>(stmt.instruction);
            for (const auto& fd : ins.fields) {
                auto resolved = schema::resolve_type_ast(schema, ks_name, fd.type);
                if (resolved.error != schema::Error::None) {
                    co_return Failure{
                        .status   = ExecutionStatus::Invalid,
                        .message  = AutoString8(resolved.message),
                        .keyspace = AutoString8(ks_name),
                    };
                }
                auto res = co_await schema::alter_udt_add_field(schema, *ks, stmt.name.table_name, AutoString8(fd.name.identifier), move(resolved.value));
                if (res.error != schema::Error::None) {
                    co_return Failure{
                        .status   = ExecutionStatus::Invalid,
                        .message  = AutoString8(res.message),
                        .keyspace = AutoString8(ks_name),
                    };
                }
            }
        } else {
            const auto& ins = get<AlterType::RenameFieldInstruction>(stmt.instruction);
            auto        res = co_await schema::alter_udt_rename_fields(schema, *ks, stmt.name.table_name, ins.old_to_new_fields);
            if (res.error != schema::Error::None) {
                co_return Failure{
                    .status   = ExecutionStatus::Invalid,
                    .message  = AutoString8(res.message),
                    .keyspace = AutoString8(ks_name),
                };
            }
        }
        co_return schema_changed(SchemaChangeType::Updated, SchemaChangeTarget::Type, ks_name, stmt.name.table_name);
    }

    coroutine::Task<ExecutionResult> execute_ddl(schema::Schema& schema, pager::Tx, String8 current_keyspace, const DropType& stmt) {
        String8 ks_name = resolve_ks_name(stmt.name.keyspace_name, current_keyspace);
        auto    ksr     = resolve_ks(schema, ks_name);
        if (ksr.error) {
            if (stmt.if_exists && ksr.not_found) {
                co_return Done{};
            }
            co_return move(*ksr.error);
        }
        auto ks = ksr.ks;
        if (schema::read_udt(*ks, stmt.name.table_name).value == nullptr) {
            if (stmt.if_exists) {
                co_return Done{};
            }
            co_return Failure{
                .status   = ExecutionStatus::Invalid,
                .message  = AutoString8("Type ") + AutoString8(ks_name) + "." + AutoString8(stmt.name.table_name) + " does not exist",
                .keyspace = AutoString8(ks_name),
            };
        }
        auto res = co_await schema::delete_udt(schema, *ks, stmt.name.table_name);
        if (res.error != schema::Error::None) {
            co_return Failure{
                .status   = ExecutionStatus::Invalid,
                .message  = AutoString8(res.message),
                .keyspace = AutoString8(ks_name),
            };
        }
        co_return schema_changed(SchemaChangeType::Dropped, SchemaChangeTarget::Type, ks_name, stmt.name.table_name);
    }
}
