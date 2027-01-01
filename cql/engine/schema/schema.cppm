export module cql.engine.schema;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.dynamic.shared;
import plexdb.dynamic.shared_list;
import plexdb.pager;
import plexdb.btree;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.column_types;
import cql.language.statements;
import cql.language.types;
import cql.engine.storage.clustering_compare;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::schema {
#pragma pack(push, 1)
    struct PartitionEntry {
        // if (table has clustering keys) then (clustering btree page) else (row blob page)
        U64 data_page;
        // if (this partition contains static columns) then (static row blob page) else (0)
        U64 static_page;
    };
    static_assert(sizeof(PartitionEntry) == 16);
#pragma pack(pop)

    // Keys of typed components compared per component; used by the clustering and index BTrees
    using ClusteringKeyPolicy = btree::VarlenKeyPolicy<clustering_compare::ClusteringKeyComparator>;

    struct PartitionKey {
        S64 token;
        U64 tie; // tells apart partitions that share a token

        friend auto operator<=>(const PartitionKey&, const PartitionKey&) = default;
    };

    // Outer partition BTree: PartitionKey → PartitionEntry ++ [partition-key columns]. Ordered by
    // token, then key, as Cassandra orders partitions.
    // @note read and written through cql.engine.storage.partition_tree
    // Each tree is read or written through the handle type `H`.
    template<pager::Handle H>
    using PartitionBTree = btree::BTreePaged<btree::FixedKeyPolicy<PartitionKey>, btree::VarlenValuePolicy, H>;

    // Inner clustering BTree: ck_bytes → row_page (U64)
    template<pager::Handle H>
    using ClusteringBTree = btree::BTreePaged<ClusteringKeyPolicy, btree::FixedValuePolicy<sizeof(U64)>, H>;

#pragma pack(push, 1)
    // static_page/row_page of the indexed row, captured at index-entry-write time so a hit
    // jumps straight to the row without re-walking the partition/clustering BTrees. row_page
    // is 0 for an entry keyed off a static column (no single row owns the value).
    struct IndexEntry {
        U64 static_page;
        U64 row_page;
    };
    static_assert(sizeof(IndexEntry) == 16);
#pragma pack(pop)

    // Secondary index BTree: index_key → IndexEntry. Same key policy shape as
    // ClusteringBTree — an index key is a longer sequence of typed components (indexed
    // value, then partition token, then pk columns, then ck columns; see Index::key_specs)
    // using the identical wire encoding and comparator.
    template<pager::Handle H>
    using IndexBTree = btree::BTreePaged<ClusteringKeyPolicy, btree::FixedValuePolicy<sizeof(IndexEntry)>, H>;

    // Deletions BTree: PartitionKey → the page of a blob holding the partition's deletions ++
    // [partition-key columns], kept apart from its live rows so that reads never see them.
    template<pager::Handle H>
    using DeletionsBTree = PartitionBTree<H>;
}

// ============================================================================
// schema
// ============================================================================
export namespace cql::schema {
    // The layout of stored keys, rows and schema rows.
    constexpr U64 SCHEMA_FORMAT_VERSION = 10;

    enum class KeyKind : U8 {
        None = 0,
        PartitionKey,
        ClusteringKey,
    };

    enum class IndexKind : U8 {
        Values = 0,
        Keys,
        Entries,
        Full,
    };

    enum class ReplicationClass : U8 {
        Unknown = 0,
        SimpleStrategy,
        NetworkTopologyStrategy,
        LocalStrategy,
    };

    // A table's columns are indexed by storage slot: a stored row holds its cells by slot.
    struct Column {
        // A slot whose column was dropped. Only a column re-added with the same name, type and
        // kind takes the slot again.
        bool        dropped       = false;
        S64         dropped_at_us = MIN_S64; // MIN_S64: never dropped
        bool        is_static     = false;
        AutoString8 name;
        type::Type  type;
        KeyKind     key_kind     = KeyKind::None;
        U16         key_position = 0;
        // @note clustering_order only meaningful when key_kind == ClusteringKey; default ASC.
        Sort clustering_order = Sort::ASC;
    };

    struct IndexDescriptor {
        AutoString8 name;
        U64         col_idx; // which column in tbl.cols is indexed
        IndexKind   kind;
        U64         btree_page = 0; // header page of the IndexBTree
    };

    struct Index {
        AutoString8 name;
        U64         col_idx;
        IndexKind   kind;
        U64         btree_page = 0;
        // see make_index_key_specs
        DynamicArray<clustering_compare::ClusteringColumnSpec> key_specs;
    };

    // The table options the engine acts on; system_schema.tables holds every option.
    struct TableOptions {
        S64 default_ttl_ms   = 0;
        S32 gc_grace_seconds = 864000;
    };

    struct UserType {
        AutoString8               name;
        DynamicArray<AutoString8> field_names;
        type::UDT                 udt; // views into name and field_names
    };

    // A keyspace's user-defined types. Column types point at their `udt`.
    struct UserTypes {
        AutoString8                           keyspace;
        DynamicDeque<UserType>                types; // stable addresses
        DynamicTaggedMap<String8, type::UDT*> by_name;
    };

    constexpr U16 NOT_BUILTIN = MAX_U16;

    // What defines a table; make_table derives the rest of its Table.
    struct TableDescriptor {
        AutoString8 name;
        UUID        id;
        // Index of the built-in table's definition, or NOT_BUILTIN for a user table.
        U16 builtin = NOT_BUILTIN;
        // Rows are computed on each read rather than stored.
        bool                          generated = false;
        DynamicArray<Column>          cols;
        DynamicArray<IndexDescriptor> indexes;
        U64                           partition_page = 0; // header page of the PartitionBTree
        U64                           deletions_page = 0; // header page of the DeletionsBTree, 0 when rows are only deleted physically
        TableOptions                  options;
        Shared<UserTypes>             types; // the user types its column types point into
    };

    struct Table {
        AutoString8          name;
        UUID                 id;
        U16                  builtin   = NOT_BUILTIN;
        bool                 generated = false;
        DynamicArray<Column> cols;
        DynamicArray<U64>    partition_key_col_indices;  // sorted by key_position
        DynamicArray<U64>    clustering_key_col_indices; // sorted by key_position
        // One entry per clustering_key_col_indices entry, same order — feeds ClusteringKeyComparator.
        DynamicArray<clustering_compare::ClusteringColumnSpec> clustering_key_specs;
        // [bigint: token] ++ one entry per partition_key_col_indices entry — the partition key
        DynamicArray<clustering_compare::ClusteringColumnSpec> partition_key_specs;
        DynamicArray<U64>                                      static_col_indices;  // sorted alphabetically by name
        DynamicArray<U64>                                      regular_col_indices; // sorted alphabetically by name
        // Cassandra SELECT * ordering: partition, clustering, static (alphabetical), regular (alphabetical).
        DynamicArray<U64>              select_star_col_indices;
        DynamicArray<Index>            indexes;
        DynamicTaggedMap<String8, U64> cols_by_name;
        DynamicTaggedMap<String8, U64> indexes_by_name;
        U64                            partition_page = 0;
        U64                            deletions_page = 0;
        TableOptions                   options;
        Shared<UserTypes>              types;
    };

    struct Keyspace {
        AutoString8                       name;
        bool                              builtin    = false;
        bool                              is_virtual = false;
        SharedList<Table>                 tbls;
        DynamicTaggedMap<String8, Table*> tbls_by_name;
        Shared<UserTypes>                 types;
        ReplicationClass                  replication_class  = ReplicationClass::Unknown;
        U64                               replication_factor = 0;
        bool                              do_durable_writes  = false;
    };

    struct Schema {
        SharedList<Keyspace>                 keyspaces;
        DynamicTaggedMap<String8, Keyspace*> keyspaces_by_name;
        // @note in-memory schema epoch: monotonic counter bumped on every publish.
        U64 version = 0;
        // Changes with the stored schema; reported as Cassandra's schema version.
        UUID digest;
    };

    // A keyspace the engine defines.
    bool is_builtin_keyspace(String8 name);
    // A built-in keyspace, or a name Cassandra reserves for one; no user keyspace may take it.
    bool is_reserved_keyspace(String8 name);

    Table           make_table(TableDescriptor desc);
    TableDescriptor descriptor_of(const Table& tbl);

    // Adds or replaces a keyspace.
    void put_keyspace(Schema& schema, Keyspace keyspace);
    void remove_keyspace(Schema& schema, String8 name);
    // Adds or replaces a table.
    void put_table(Keyspace& keyspace, Table table);
    void remove_table(Keyspace& keyspace, String8 name);

    // the table's partition BTree accessed through `tx`
    template<pager::Handle H>
    PartitionBTree<H> partition_btree(const Table& tbl, H tx);
    template<pager::Handle H>
    IndexBTree<H> index_btree(const Index& idx, H tx);
    template<pager::Handle H>
    DeletionsBTree<H> deletions_btree(const Table& tbl, H tx);

    bool                has_clustering_keys(const Table& tbl);
    bool                has_counters(const Table& tbl);
    ClusteringKeyPolicy make_clustering_key_policy(const Table& tbl);
    // The components of an index key: the indexed value (map key then value for
    // IndexKind::Entries), then the partition key (token first), then the clustering key.
    DynamicArray<clustering_compare::ClusteringColumnSpec> make_index_key_specs(const Table& tbl, U64 col_idx, IndexKind kind);
    ClusteringKeyPolicy                                    make_index_key_policy(const Index& idx);
    // Whether an index of `kind` can be built on a column of this type.
    bool index_key_kind_supported(const type::Type& col_type, IndexKind kind);
    // whether an index of `kind` keys on the column's whole value (a scalar, a tuple, a user type
    // or a full() collection) rather than on the elements of a collection
    bool indexes_whole_value(const type::Type& col_type, IndexKind kind);

    // ========================================================================
    // errors and result wrapper
    // ========================================================================
    enum class Error {
        None = 0,
        InvalidOptions,
        SyntaxOptions,
        MissingKeyspace,
        MissingPrimaryKey,
        ColumnNameCollision,
        MissingTable,
        MissingColumn,
        MissingIndex,
        MissingType,
        TypeInUse,
    };
    template<typename T>
    struct Result {
        T       value;
        Error   error   = Error::None;
        String8 message = "";
    };
    template<>
    struct Result<void> {
        Error   error   = Error::None;
        String8 message = "";
    };

    // ========================================================================
    // keyspace options
    // ========================================================================
    struct KeyspaceOptionsParsed {
        ReplicationClass replication_class  = ReplicationClass::SimpleStrategy;
        U64              replication_factor = 1;
        bool             do_durable_writes  = true;
    };
    // Options the statement does not set keep their value in `base`.
    Result<KeyspaceOptionsParsed> parse_keyspace_options(const Options& opts, KeyspaceOptionsParsed base = {});

    // ========================================================================
    // lookups (O(1) via *_by_name maps)
    // ========================================================================
    Result<Keyspace*>  read_keyspace(const Schema& schema, String8 name);
    Result<Table*>     read_table(const Keyspace& ks, String8 name);
    Optional<U64>      find_column(const Table& tbl, String8 name);
    const Index*       find_index(const Table& tbl, U64 col_idx, IndexKind kind);
    Result<Index*>     read_index(Table& tbl, String8 name);
    Result<type::UDT*> read_udt(const Keyspace& ks, String8 name);

    // ========================================================================
    // user-defined types
    // ========================================================================
    bool type_references_udt(const type::Type& t, const type::UDT* target);

    struct UdtDependent {
        AutoString8 description;
    };
    DynamicArray<UdtDependent> find_udt_dependents(const Keyspace& ks, String8 name);
}
