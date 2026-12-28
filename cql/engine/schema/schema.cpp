module;
#include <coroutine>
#include <plexdb/macros/macros.h>

module cql.engine.schema;

import plexdb.os;
import plexdb.sort;
import plexdb.dynamic.tagged_union;

import cql.engine.schema.builtin;
import cql.log;

using namespace plexdb;
using namespace cql::column_types;

// ============================================================================
// tables
// ============================================================================
namespace cql::schema {
    static String8 cstr(const char* s) {
        return String8(s, __builtin_strlen(s));
    }

    bool is_builtin_keyspace(String8 name) {
        for (const builtin::KeyspaceSpec& k : builtin::KEYSPACES) {
            if (cstr(k.name) == name) {
                return true;
            }
        }
        return false;
    }

    bool is_reserved_keyspace(String8 name) {
        for (const char* k : builtin::RESERVED_KEYSPACES) {
            if (cstr(k) == name) {
                return true;
            }
        }
        return is_builtin_keyspace(name);
    }

    Table make_table(TableDescriptor desc) {
        Table tbl{
            .name                       = move(desc.name),
            .id                         = desc.id,
            .builtin                    = desc.builtin,
            .generated                  = desc.generated,
            .cols                       = move(desc.cols),
            .partition_key_col_indices  = {},
            .clustering_key_col_indices = {},
            .clustering_key_specs       = {},
            .partition_key_specs        = {},
            .static_col_indices         = {},
            .regular_col_indices        = {},
            .select_star_col_indices    = {},
            .indexes                    = {},
            .cols_by_name               = {},
            .indexes_by_name            = {},
            .partition_page             = desc.partition_page,
            .deletions_page             = desc.deletions_page,
            .options                    = desc.options,
            .types                      = move(desc.types),
        };
        for (U64 ci = 0; ci < tbl.cols.length; ci++) {
            const Column& col = tbl.cols[ci];
            if (col.dropped) {
                continue;
            }
            insert(tbl.cols_by_name, String8(col.name), ci);
            if (col.key_kind == KeyKind::PartitionKey) {
                push_back(tbl.partition_key_col_indices, ci);
            } else if (col.key_kind == KeyKind::ClusteringKey) {
                push_back(tbl.clustering_key_col_indices, ci);
            } else if (col.is_static) {
                push_back(tbl.static_col_indices, ci);
            } else {
                push_back(tbl.regular_col_indices, ci);
            }
        }
        auto by_key_position = [&tbl](U64 a, U64 b) {
            return tbl.cols[a].key_position < tbl.cols[b].key_position;
        };
        auto by_name = [&tbl](U64 a, U64 b) {
            const String8& na  = tbl.cols[a].name;
            const String8& nb  = tbl.cols[b].name;
            U64            lim = min(na.length, nb.length);
            S32            cmp = lim > 0 ? os::memory_compare(na.data, nb.data, lim) : 0;
            return cmp != 0 ? cmp < 0 : na.length < nb.length;
        };
        sort::small_sort<U64, U64>(tbl.partition_key_col_indices, by_key_position);
        sort::small_sort<U64, U64>(tbl.clustering_key_col_indices, by_key_position);
        sort::small_sort<U64, U64>(tbl.static_col_indices, by_name);
        sort::sort<U64, U64>(tbl.regular_col_indices, by_name);

        for (U64 ci : tbl.clustering_key_col_indices) {
            push_back(
                tbl.clustering_key_specs,
                clustering_compare::ClusteringColumnSpec{.type = tbl.cols[ci].type, .direction = tbl.cols[ci].clustering_order}
            );
        }
        push_back(tbl.partition_key_specs, clustering_compare::ClusteringColumnSpec{.type = {type::Basic::bigint}, .direction = Sort::ASC});
        for (U64 ci : tbl.partition_key_col_indices) {
            push_back(tbl.partition_key_specs, clustering_compare::ClusteringColumnSpec{.type = tbl.cols[ci].type, .direction = Sort::ASC});
        }

        reserve(tbl.select_star_col_indices, tbl.partition_key_col_indices.length + tbl.clustering_key_col_indices.length + tbl.static_col_indices.length + tbl.regular_col_indices.length);
        for (U64 ci : tbl.partition_key_col_indices) {
            push_back(tbl.select_star_col_indices, ci);
        }
        for (U64 ci : tbl.clustering_key_col_indices) {
            push_back(tbl.select_star_col_indices, ci);
        }
        for (U64 ci : tbl.static_col_indices) {
            push_back(tbl.select_star_col_indices, ci);
        }
        for (U64 ci : tbl.regular_col_indices) {
            push_back(tbl.select_star_col_indices, ci);
        }

        for (IndexDescriptor& idx : desc.indexes) {
            push_back(tbl.indexes, Index{
                                       .name       = move(idx.name),
                                       .col_idx    = idx.col_idx,
                                       .kind       = idx.kind,
                                       .btree_page = idx.btree_page,
                                       .key_specs  = make_index_key_specs(tbl, idx.col_idx, idx.kind),
                                   });
        }
        for (U64 i = 0; i < tbl.indexes.length; i++) {
            insert(tbl.indexes_by_name, String8(tbl.indexes[i].name), i);
        }
        return tbl;
    }

    TableDescriptor descriptor_of(const Table& tbl) {
        DynamicArray<IndexDescriptor> indexes;
        for (const Index& idx : tbl.indexes) {
            push_back(indexes, IndexDescriptor{.name = idx.name, .col_idx = idx.col_idx, .kind = idx.kind, .btree_page = idx.btree_page});
        }
        return TableDescriptor{
            .name           = tbl.name,
            .id             = tbl.id,
            .builtin        = tbl.builtin,
            .generated      = tbl.generated,
            .cols           = tbl.cols,
            .indexes        = move(indexes),
            .partition_page = tbl.partition_page,
            .deletions_page = tbl.deletions_page,
            .options        = tbl.options,
            .types          = tbl.types,
        };
    }

    // @note a Table's name maps view its own strings, so a copy is made again from its descriptor
    static Table copy_table(const Table& tbl) {
        return make_table(descriptor_of(tbl));
    }

    static Keyspace copy_keyspace(const Keyspace& ks) {
        return ks;
    }

    static void index_keyspaces(Schema& schema) {
        clear(schema.keyspaces_by_name);
        for (Keyspace& ks : schema.keyspaces) {
            insert(schema.keyspaces_by_name, String8(ks.name), &ks);
        }
    }

    static void index_tables(Keyspace& keyspace) {
        clear(keyspace.tbls_by_name);
        for (Table& tbl : keyspace.tbls) {
            insert(keyspace.tbls_by_name, String8(tbl.name), &tbl);
        }
    }

    void put_keyspace(Schema& schema, Keyspace keyspace) {
        remove_keyspace(schema, keyspace.name);
        push_front(schema.keyspaces, move(keyspace));
        insert(schema.keyspaces_by_name, String8(schema.keyspaces.begin()->name), &*schema.keyspaces.begin());
    }

    void remove_keyspace(Schema& schema, String8 name) {
        if (remove_first(schema.keyspaces, [&](const Keyspace& ks) { return String8(ks.name) == name; }, copy_keyspace)) {
            index_keyspaces(schema);
        }
    }

    void put_table(Keyspace& keyspace, Table table) {
        remove_table(keyspace, table.name);
        push_front(keyspace.tbls, move(table));
        insert(keyspace.tbls_by_name, String8(keyspace.tbls.begin()->name), &*keyspace.tbls.begin());
    }

    void remove_table(Keyspace& keyspace, String8 name) {
        if (remove_first(keyspace.tbls, [&](const Table& tbl) { return String8(tbl.name) == name; }, copy_table)) {
            index_tables(keyspace);
        }
    }
}

// ============================================================================
// partition BTree
// ============================================================================
namespace cql::schema {
    bool has_clustering_keys(const Table& tbl) {
        return tbl.clustering_key_col_indices.length > 0;
    }

    bool has_counters(const Table& tbl) {
        for (const Column& col : tbl.cols) {
            if (!col.dropped && type::is_counter(col.type)) {
                return true;
            }
        }
        return false;
    }

    ClusteringKeyPolicy make_clustering_key_policy(const Table& tbl) {
        return ClusteringKeyPolicy{
            clustering_compare::ClusteringKeyComparator{
                TArrayView<const clustering_compare::ClusteringColumnSpec, U64>(tbl.clustering_key_specs.ptr, tbl.clustering_key_specs.length)
            }
        };
    }

    DynamicArray<clustering_compare::ClusteringColumnSpec> make_index_key_specs(const Table& tbl, U64 col_idx, IndexKind kind) {
        DynamicArray<clustering_compare::ClusteringColumnSpec> specs;
        const type::Type&                                      col_type = tbl.cols[col_idx].type;
        auto                                                   push     = [&](const type::Type& t) {
            push_back(specs, clustering_compare::ClusteringColumnSpec{.type = t, .direction = Sort::ASC});
        };

        visit(col_type.value, [&](const auto& v) {
            using T = RemoveCVRef<decltype(v)>;
            if (indexes_whole_value(col_type, kind)) {
                push(col_type);
            } else if constexpr (SameAs<T, type::List> || SameAs<T, type::Vector>) {
                push(v.element);
            } else if constexpr (SameAs<T, type::Set>) {
                push(v.key);
            } else if constexpr (SameAs<T, type::Map>) {
                switch (kind) {
                    case IndexKind::Values:
                        push(v.value);
                        break;
                    case IndexKind::Keys:
                        push(v.key);
                        break;
                    case IndexKind::Entries:
                        push(v.key);
                        push(v.value);
                        break;
                    case IndexKind::Full:
                        break;
                }
            } else {
                assert_not_implemented("index key spec for this column type");
            }
        });

        for (const auto& s : tbl.partition_key_specs) {
            push_back(specs, s);
        }
        for (const auto& s : tbl.clustering_key_specs) {
            push_back(specs, s);
        }
        return specs;
    }

    ClusteringKeyPolicy make_index_key_policy(const Index& idx) {
        return ClusteringKeyPolicy{
            clustering_compare::ClusteringKeyComparator{
                TArrayView<const clustering_compare::ClusteringColumnSpec, U64>(idx.key_specs.ptr, idx.key_specs.length)
            }
        };
    }

    static ClusteringKeyPolicy make_partition_key_policy(const Table& tbl) {
        return ClusteringKeyPolicy{
            clustering_compare::ClusteringKeyComparator{
                TArrayView<const clustering_compare::ClusteringColumnSpec, U64>(tbl.partition_key_specs.ptr, tbl.partition_key_specs.length)
            }
        };
    }

    template<pager::Handle H>
    RecordBTree<H> partition_btree(const Table& tbl, H tx) {
        return {tx, tbl.partition_page, make_partition_key_policy(tbl), btree::VarlenValuePolicy<>{}};
    }

    template<pager::Handle H>
    RecordBTree<H> clustering_btree(const Table& tbl, H tx, U64 page) {
        return {tx, page, make_clustering_key_policy(tbl), btree::VarlenValuePolicy<>{}};
    }

    template<pager::Handle H>
    RecordBTree<H> index_btree(const Index& idx, H tx) {
        return {tx, idx.btree_page, make_index_key_policy(idx), btree::VarlenValuePolicy<>{}};
    }

    template<pager::Handle H>
    RecordBTree<H> deletions_btree(const Table& tbl, H tx) {
        return {tx, tbl.deletions_page, make_partition_key_policy(tbl), btree::VarlenValuePolicy<>{}};
    }

    template RecordBTree<pager::ReadHandle>  partition_btree(const Table&, pager::ReadHandle);
    template RecordBTree<pager::WriteHandle> partition_btree(const Table&, pager::WriteHandle);
    template RecordBTree<pager::ReadHandle>  clustering_btree(const Table&, pager::ReadHandle, U64);
    template RecordBTree<pager::WriteHandle> clustering_btree(const Table&, pager::WriteHandle, U64);
    template RecordBTree<pager::ReadHandle>  index_btree(const Index&, pager::ReadHandle);
    template RecordBTree<pager::WriteHandle> index_btree(const Index&, pager::WriteHandle);
    template RecordBTree<pager::ReadHandle>  deletions_btree(const Table&, pager::ReadHandle);
    template RecordBTree<pager::WriteHandle> deletions_btree(const Table&, pager::WriteHandle);

    coroutine::Task<U64> create_btree(pager::WriteHandle tx) {
        co_return co_await btree::create_paged(tx, ClusteringKeyPolicy{}, btree::VarlenValuePolicy<>{});
    }
}

namespace cql::schema {
    bool index_key_kind_supported(const type::Type& col_type, IndexKind kind) {
        return visit(col_type.value, [&](const auto& v) -> bool {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, type::Basic> || SameAs<T, type::Tuple> || SameAs<T, type::UdtRef>) {
                return kind == IndexKind::Values;
            } else {
                return true;
            }
        });
    }

    bool indexes_whole_value(const type::Type& col_type, IndexKind kind) {
        return kind == IndexKind::Full || type_matches_tag<type::Basic>(col_type.value) || type_matches_tag<type::Tuple>(col_type.value) || type_matches_tag<type::UdtRef>(col_type.value);
    }
}

// ============================================================================
// lookups
// ============================================================================
namespace cql::schema {
    Result<Keyspace*> read_keyspace(const Schema& schema, String8 name) {
        Keyspace* const* p = find(schema.keyspaces_by_name, name);
        if (p == nullptr) {
            return {nullptr, Error::MissingKeyspace};
        }
        return {*p};
    }
    Result<Table*> read_table(const Keyspace& ks, String8 name) {
        Table* const* p = find(ks.tbls_by_name, name);
        if (p == nullptr) {
            return {nullptr, Error::MissingTable};
        }
        return {*p};
    }
    const Index* find_index(const Table& tbl, U64 col_idx, IndexKind kind) {
        for (const Index& index : tbl.indexes) {
            if (index.col_idx == col_idx && index.kind == kind) {
                return &index;
            }
        }
        return nullptr;
    }

    Optional<U64> find_column(const Table& tbl, String8 name) {
        const U64* p = find(tbl.cols_by_name, name);
        return p == nullptr ? Optional<U64>{} : Optional<U64>{*p};
    }
    Result<Index*> read_index(Table& tbl, String8 name) {
        const U64* p = find(tbl.indexes_by_name, name);
        if (p == nullptr) {
            return {nullptr, Error::MissingIndex};
        }
        return {&tbl.indexes[*p]};
    }
    Result<type::UDT*> read_udt(const Keyspace& ks, String8 name) {
        type::UDT* const* p = find(ks.types->by_name, name);
        if (p == nullptr) {
            return {nullptr, Error::MissingType};
        }
        return {*p};
    }
}

// ============================================================================
// keyspace option parsing
// ============================================================================
namespace cql::schema {
    [[nodiscard]] static Result<void> parse_replication_option(KeyspaceOptionsParsed& out, const OptionValue& v) {
        if (!type_matches_tag<MapLiteral>(v)) {
            return {Error::InvalidOptions, "replication option is not a map literal"};
        }
        const auto& map = get<MapLiteral>(v);

        // @note Cassandra rejects duplicate keys in the replication map as a SyntaxException.
        for (U64 i = 0; i < map.key_values.length; i++) {
            const auto& ki = map.key_values[i].first;
            if (!type_matches_tag<Literal>(ki.value)) {
                continue;
            }
            const auto& kic = get<Literal>(ki.value);
            if (!type_matches_tag<AutoString8>(kic.value)) {
                continue;
            }
            const auto& ki_str = get<AutoString8>(kic.value);
            for (U64 j = i + 1; j < map.key_values.length; j++) {
                const auto& kj = map.key_values[j].first;
                if (!type_matches_tag<Literal>(kj.value)) {
                    continue;
                }
                const auto& kjc = get<Literal>(kj.value);
                if (!type_matches_tag<AutoString8>(kjc.value)) {
                    continue;
                }
                if (ki_str == get<AutoString8>(kjc.value)) {
                    return {Error::SyntaxOptions, "Multiple definitions for replication option"};
                }
            }
        }

        for (const auto& [key_term, value_term] : map.key_values) {
            if (!type_matches_tag<Literal>(key_term.value)) {
                return {Error::InvalidOptions, "replication option key should be a string"};
            }
            const auto& kc = get<Literal>(key_term.value);
            if (!type_matches_tag<AutoString8>(kc.value)) {
                return {Error::InvalidOptions, "replication option key should be a string"};
            }
            const auto& key = get<AutoString8>(kc.value);

            if (key == "class") {
                if (!type_matches_tag<Literal>(value_term.value)) {
                    return {Error::InvalidOptions, "replication class should be a string"};
                }
                const auto& vc = get<Literal>(value_term.value);
                if (!type_matches_tag<AutoString8>(vc.value)) {
                    return {Error::InvalidOptions, "replication class should be a string"};
                }
                const auto& value = get<AutoString8>(vc.value);

                if (value == "SimpleStrategy" || value == "org.apache.cassandra.locator.SimpleStrategy") {
                    out.replication_class = ReplicationClass::SimpleStrategy;
                } else if (value == "NetworkTopologyStrategy" || value == "org.apache.cassandra.locator.NetworkTopologyStrategy") {
                    out.replication_class = ReplicationClass::NetworkTopologyStrategy;
                } else {
                    return {Error::InvalidOptions, "unknown replication class"};
                }
            } else if (key == "replication_factor" || key == "datacenter1") {
                // @note single node: the only datacenter is datacenter1, so its NetworkTopologyStrategy factor is the keyspace factor
                if (!type_matches_tag<Literal>(value_term.value)) {
                    return {Error::InvalidOptions, "replication factor should be an integer"};
                }
                const auto& vc    = get<Literal>(value_term.value);
                S64         value = 0;
                if (type_matches_tag<S64>(vc.value)) {
                    value = get<S64>(vc.value);
                } else if (type_matches_tag<AutoString8>(vc.value)) {
                    value = s64_from_str(get<AutoString8>(vc.value));
                    if (value == 0) {
                        return {Error::InvalidOptions, "replication factor should be an integer"};
                    }
                } else {
                    return {Error::InvalidOptions, "replication factor should be an integer"};
                }
                if (value <= 0) {
                    return {Error::InvalidOptions, "replication factor must be strictly positive"};
                }
                out.replication_factor = static_cast<U64>(value);
            } else {
                // NetworkTopologyStrategy: non-class keys are DC names.
                // The current single-node build only knows "datacenter1".
                if (out.replication_class == ReplicationClass::NetworkTopologyStrategy) {
                    if (key != "datacenter1") {
                        thread_local AutoString8 msg;
                        msg = AutoString8("Unrecognized datacenter name '") + String8(key) + AutoString8("'");
                        return {Error::InvalidOptions, String8(msg)};
                    }
                }
            }
        }
        return {};
    }

    Result<KeyspaceOptionsParsed> parse_keyspace_options(const Options& opts, KeyspaceOptionsParsed base) {
        KeyspaceOptionsParsed out = base;
        for (const auto& [key, value] : opts.identifier_values) {
            if (key == "replication") {
                if (auto r = parse_replication_option(out, value); r.error != Error::None) {
                    return {{}, r.error, r.message};
                }
            } else if (key == "durable_writes") {
                if (!type_matches_tag<Literal>(value)) {
                    return {{}, Error::InvalidOptions, "durable write option should be a boolean"};
                }
                const auto& vc = get<Literal>(value);
                if (!type_matches_tag<bool>(vc.value)) {
                    return {{}, Error::InvalidOptions, "durable write option should be a boolean"};
                }
                out.do_durable_writes = get<bool>(vc.value);
            } else {
                return {{}, Error::SyntaxOptions, "Unknown property in keyspace WITH"};
            }
        }
        return {out};
    }
}
// ============================================================================
// user-defined types
// ============================================================================
namespace cql::schema {
    bool type_references_udt(const type::Type& t, const type::UDT* target) {
        return visit(t.value, [&](const auto& v) -> bool {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, type::Basic>) {
                return false;
            } else if constexpr (SameAs<T, type::List> || SameAs<T, type::Vector>) {
                return type_references_udt(v.element, target);
            } else if constexpr (SameAs<T, type::Set>) {
                return type_references_udt(v.key, target);
            } else if constexpr (SameAs<T, type::Map>) {
                return type_references_udt(v.key, target) || type_references_udt(v.value, target);
            } else if constexpr (SameAs<T, type::Tuple>) {
                for (const auto& e : v.elements) {
                    if (type_references_udt(e, target)) {
                        return true;
                    }
                }
                return false;
            } else {
                static_assert(SameAs<T, type::UdtRef>, "unhandled Type variant in type_references_udt");
                if (v.udt == target) {
                    return true;
                }
                for (const auto& ft : v.udt->field_types) {
                    if (type_references_udt(ft, target)) {
                        return true;
                    }
                }
                return false;
            }
        });
    }

    DynamicArray<UdtDependent> find_udt_dependents(const Keyspace& ks, String8 name) {
        DynamicArray<UdtDependent> out;
        type::UDT* const*          target_p = find(ks.types->by_name, name);
        if (target_p == nullptr) {
            return out;
        }
        type::UDT* target = *target_p;
        for (const Table& tbl : ks.tbls) {
            for (const Column& col : tbl.cols) {
                if (col.dropped) {
                    continue;
                }
                if (type_references_udt(col.type, target)) {
                    UdtDependent dep{};
                    dep.description = AutoString8(tbl.name) + "." + AutoString8(col.name);
                    push_back(out, move(dep));
                }
            }
        }
        // other UDTs in same keyspace
        for (auto it = ks.types->by_name.begin(); it != ks.types->by_name.end(); ++it) {
            type::UDT* udt = (*it).second;
            if (udt == target) {
                continue;
            }
            for (const auto& ft : udt->field_types) {
                if (type_references_udt(ft, target)) {
                    UdtDependent dep{};
                    dep.description = "type "_as + AutoString8(udt->name);
                    push_back(out, move(dep));
                    break;
                }
            }
        }
        return out;
    }
}
