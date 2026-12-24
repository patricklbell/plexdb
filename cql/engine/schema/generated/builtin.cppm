// GENERATED FILE — do not edit by hand.
// Produced by cql/codegen/generate.py from cql/codegen/builtin.json.
// Re-run that script after editing the spec; do not hand-patch this file.

export module cql.engine.schema.builtin;

import plexdb.base;

using namespace plexdb;

export namespace cql::schema::builtin {
    enum class ColumnRole : U8 {
        PartitionKey,
        Clustering,
        Regular,
    };

    struct ColumnSpec {
        const char* name;
        const char* type; // CQL type text
        ColumnRole  role;
        U16         position; // in the partition or clustering key
        bool        descending;
    };

    struct TableSpec {
        const char*       keyspace;
        const char*       name;
        bool              generated; // computed on each read rather than stored
        Array<U8, 16>     id;
        const ColumnSpec* columns; // in storage-slot order
        U16               column_count;
    };

    struct KeyspaceSpec {
        const char* name;
        bool        is_virtual;        // listed in system_virtual_schema rather than system_schema
        const char* replication_class; // empty for a virtual keyspace
    };

    inline constexpr KeyspaceSpec KEYSPACES[] = {
        {               "system", false, "org.apache.cassandra.locator.LocalStrategy"},
        {        "system_schema", false, "org.apache.cassandra.locator.LocalStrategy"},
        {        "system_traces", false, "org.apache.cassandra.locator.LocalStrategy"},
        {          "system_auth", false, "org.apache.cassandra.locator.LocalStrategy"},
        {         "system_views",  true,                                           ""},
        {"system_virtual_schema",  true,                                           ""},
    };

    inline constexpr const char* RESERVED_KEYSPACES[] = {
        "system_distributed",
    };

    inline constexpr ColumnSpec COLUMNS_0[] = {
        { "keyspace_name",                    "text", ColumnRole::PartitionKey, 0, false},
        {"durable_writes",                 "boolean",      ColumnRole::Regular, 0, false},
        {   "replication", "frozen<map<text, text>>",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_1[] = {
        {              "keyspace_name",                    "text", ColumnRole::PartitionKey, 0, false},
        {                 "table_name",                    "text",   ColumnRole::Clustering, 0, false},
        {    "additional_write_policy",                    "text",      ColumnRole::Regular, 0, false},
        {        "allow_auto_snapshot",                 "boolean",      ColumnRole::Regular, 0, false},
        {     "bloom_filter_fp_chance",                  "double",      ColumnRole::Regular, 0, false},
        {                    "caching", "frozen<map<text, text>>",      ColumnRole::Regular, 0, false},
        {                        "cdc",                 "boolean",      ColumnRole::Regular, 0, false},
        {                    "comment",                    "text",      ColumnRole::Regular, 0, false},
        {                 "compaction", "frozen<map<text, text>>",      ColumnRole::Regular, 0, false},
        {                "compression", "frozen<map<text, text>>",      ColumnRole::Regular, 0, false},
        {           "crc_check_chance",                  "double",      ColumnRole::Regular, 0, false},
        { "dclocal_read_repair_chance",                  "double",      ColumnRole::Regular, 0, false},
        {       "default_time_to_live",                     "int",      ColumnRole::Regular, 0, false},
        {                 "extensions", "frozen<map<text, blob>>",      ColumnRole::Regular, 0, false},
        {                      "flags",       "frozen<set<text>>",      ColumnRole::Regular, 0, false},
        {           "gc_grace_seconds",                     "int",      ColumnRole::Regular, 0, false},
        {                         "id",                    "uuid",      ColumnRole::Regular, 0, false},
        {        "incremental_backups",                 "boolean",      ColumnRole::Regular, 0, false},
        {         "max_index_interval",                     "int",      ColumnRole::Regular, 0, false},
        {                   "memtable",                    "text",      ColumnRole::Regular, 0, false},
        {"memtable_flush_period_in_ms",                     "int",      ColumnRole::Regular, 0, false},
        {         "min_index_interval",                     "int",      ColumnRole::Regular, 0, false},
        {                "read_repair",                    "text",      ColumnRole::Regular, 0, false},
        {         "read_repair_chance",                  "double",      ColumnRole::Regular, 0, false},
        {          "speculative_retry",                    "text",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_2[] = {
        {    "keyspace_name", "text", ColumnRole::PartitionKey, 0, false},
        {       "table_name", "text",   ColumnRole::Clustering, 0, false},
        {      "column_name", "text",   ColumnRole::Clustering, 1, false},
        { "clustering_order", "text",      ColumnRole::Regular, 0, false},
        {"column_name_bytes", "blob",      ColumnRole::Regular, 0, false},
        {             "kind", "text",      ColumnRole::Regular, 0, false},
        {         "position",  "int",      ColumnRole::Regular, 0, false},
        {             "type", "text",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_3[] = {
        {"keyspace_name",      "text", ColumnRole::PartitionKey, 0, false},
        {   "table_name",      "text",   ColumnRole::Clustering, 0, false},
        {  "column_name",      "text",   ColumnRole::Clustering, 1, false},
        { "dropped_time", "timestamp",      ColumnRole::Regular, 0, false},
        {         "kind",      "text",      ColumnRole::Regular, 0, false},
        {         "type",      "text",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_4[] = {
        {"keyspace_name",                    "text", ColumnRole::PartitionKey, 0, false},
        {   "table_name",                    "text",   ColumnRole::Clustering, 0, false},
        {   "index_name",                    "text",   ColumnRole::Clustering, 1, false},
        {         "kind",                    "text",      ColumnRole::Regular, 0, false},
        {      "options", "frozen<map<text, text>>",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_5[] = {
        {"keyspace_name",                    "text", ColumnRole::PartitionKey, 0, false},
        {   "table_name",                    "text",   ColumnRole::Clustering, 0, false},
        { "trigger_name",                    "text",   ColumnRole::Clustering, 1, false},
        {      "options", "frozen<map<text, text>>",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_6[] = {
        {"keyspace_name",               "text", ColumnRole::PartitionKey, 0, false},
        {    "type_name",               "text",   ColumnRole::Clustering, 0, false},
        {  "field_names", "frozen<list<text>>",      ColumnRole::Regular, 0, false},
        {  "field_types", "frozen<list<text>>",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_7[] = {
        {              "keyspace_name",                    "text", ColumnRole::PartitionKey, 0, false},
        {                  "view_name",                    "text",   ColumnRole::Clustering, 0, false},
        {    "additional_write_policy",                    "text",      ColumnRole::Regular, 0, false},
        {              "base_table_id",                    "uuid",      ColumnRole::Regular, 0, false},
        {            "base_table_name",                    "text",      ColumnRole::Regular, 0, false},
        {     "bloom_filter_fp_chance",                  "double",      ColumnRole::Regular, 0, false},
        {                    "caching", "frozen<map<text, text>>",      ColumnRole::Regular, 0, false},
        {                        "cdc",                 "boolean",      ColumnRole::Regular, 0, false},
        {                    "comment",                    "text",      ColumnRole::Regular, 0, false},
        {                 "compaction", "frozen<map<text, text>>",      ColumnRole::Regular, 0, false},
        {                "compression", "frozen<map<text, text>>",      ColumnRole::Regular, 0, false},
        {           "crc_check_chance",                  "double",      ColumnRole::Regular, 0, false},
        { "dclocal_read_repair_chance",                  "double",      ColumnRole::Regular, 0, false},
        {       "default_time_to_live",                     "int",      ColumnRole::Regular, 0, false},
        {                 "extensions", "frozen<map<text, blob>>",      ColumnRole::Regular, 0, false},
        {           "gc_grace_seconds",                     "int",      ColumnRole::Regular, 0, false},
        {                         "id",                    "uuid",      ColumnRole::Regular, 0, false},
        {        "include_all_columns",                 "boolean",      ColumnRole::Regular, 0, false},
        {         "max_index_interval",                     "int",      ColumnRole::Regular, 0, false},
        {                   "memtable",                    "text",      ColumnRole::Regular, 0, false},
        {"memtable_flush_period_in_ms",                     "int",      ColumnRole::Regular, 0, false},
        {         "min_index_interval",                     "int",      ColumnRole::Regular, 0, false},
        {                "read_repair",                    "text",      ColumnRole::Regular, 0, false},
        {         "read_repair_chance",                  "double",      ColumnRole::Regular, 0, false},
        {          "speculative_retry",                    "text",      ColumnRole::Regular, 0, false},
        {               "where_clause",                    "text",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_8[] = {
        {       "keyspace_name",               "text", ColumnRole::PartitionKey, 0, false},
        {       "function_name",               "text",   ColumnRole::Clustering, 0, false},
        {      "argument_types", "frozen<list<text>>",   ColumnRole::Clustering, 1, false},
        {      "argument_names", "frozen<list<text>>",      ColumnRole::Regular, 0, false},
        {                "body",               "text",      ColumnRole::Regular, 0, false},
        {"called_on_null_input",            "boolean",      ColumnRole::Regular, 0, false},
        {            "language",               "text",      ColumnRole::Regular, 0, false},
        {         "return_type",               "text",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_9[] = {
        { "keyspace_name",               "text", ColumnRole::PartitionKey, 0, false},
        {"aggregate_name",               "text",   ColumnRole::Clustering, 0, false},
        {"argument_types", "frozen<list<text>>",   ColumnRole::Clustering, 1, false},
        {    "final_func",               "text",      ColumnRole::Regular, 0, false},
        {      "initcond",               "text",      ColumnRole::Regular, 0, false},
        {   "return_type",               "text",      ColumnRole::Regular, 0, false},
        {    "state_func",               "text",      ColumnRole::Regular, 0, false},
        {    "state_type",               "text",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_10[] = {
        {"keyspace_name",   "text", ColumnRole::PartitionKey, 0, false},
        {   "table_name",   "text",   ColumnRole::Clustering, 0, false},
        {         "kind",   "text",   ColumnRole::Clustering, 1, false},
        {         "name",   "text",   ColumnRole::Clustering, 2, false},
        {    "root_page", "bigint",      ColumnRole::Regular, 0, false},
        {         "slot",    "int",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_11[] = {
        {                    "key",            "text", ColumnRole::PartitionKey, 0, false},
        {           "bootstrapped",            "text",      ColumnRole::Regular, 0, false},
        {      "broadcast_address",            "inet",      ColumnRole::Regular, 0, false},
        {         "broadcast_port",             "int",      ColumnRole::Regular, 0, false},
        {           "cluster_name",            "text",      ColumnRole::Regular, 0, false},
        {            "cql_version",            "text",      ColumnRole::Regular, 0, false},
        {            "data_center",            "text",      ColumnRole::Regular, 0, false},
        {                "host_id",            "uuid",      ColumnRole::Regular, 0, false},
        {         "listen_address",            "inet",      ColumnRole::Regular, 0, false},
        {            "listen_port",             "int",      ColumnRole::Regular, 0, false},
        {"native_protocol_version",            "text",      ColumnRole::Regular, 0, false},
        {            "partitioner",            "text",      ColumnRole::Regular, 0, false},
        {                   "rack",            "text",      ColumnRole::Regular, 0, false},
        {        "release_version",            "text",      ColumnRole::Regular, 0, false},
        {            "rpc_address",            "inet",      ColumnRole::Regular, 0, false},
        {               "rpc_port",             "int",      ColumnRole::Regular, 0, false},
        {         "schema_version",            "uuid",      ColumnRole::Regular, 0, false},
        {                 "tokens",       "set<text>",      ColumnRole::Regular, 0, false},
        {             "extensions", "map<text, blob>",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_12[] = {
        {           "peer",      "inet", ColumnRole::PartitionKey, 0, false},
        {    "data_center",      "text",      ColumnRole::Regular, 0, false},
        {        "host_id",      "uuid",      ColumnRole::Regular, 0, false},
        {   "preferred_ip",      "inet",      ColumnRole::Regular, 0, false},
        {           "rack",      "text",      ColumnRole::Regular, 0, false},
        {"release_version",      "text",      ColumnRole::Regular, 0, false},
        {    "rpc_address",      "inet",      ColumnRole::Regular, 0, false},
        { "schema_version",      "uuid",      ColumnRole::Regular, 0, false},
        {         "tokens", "set<text>",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_13[] = {
        {           "peer",      "inet", ColumnRole::PartitionKey, 0, false},
        {      "peer_port",       "int",   ColumnRole::Clustering, 0, false},
        {    "data_center",      "text",      ColumnRole::Regular, 0, false},
        {        "host_id",      "uuid",      ColumnRole::Regular, 0, false},
        { "native_address",      "inet",      ColumnRole::Regular, 0, false},
        {    "native_port",       "int",      ColumnRole::Regular, 0, false},
        {   "preferred_ip",      "inet",      ColumnRole::Regular, 0, false},
        { "preferred_port",       "int",      ColumnRole::Regular, 0, false},
        {           "rack",      "text",      ColumnRole::Regular, 0, false},
        {"release_version",      "text",      ColumnRole::Regular, 0, false},
        { "schema_version",      "uuid",      ColumnRole::Regular, 0, false},
        {         "tokens", "set<text>",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_14[] = {
        {"table_name", "text", ColumnRole::PartitionKey, 0, false},
        {"index_name", "text",   ColumnRole::Clustering, 0, false},
        {     "value", "blob",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_15[] = {
        {        "role",      "text", ColumnRole::PartitionKey, 0, false},
        {   "can_login",   "boolean",      ColumnRole::Regular, 0, false},
        {"is_superuser",   "boolean",      ColumnRole::Regular, 0, false},
        {   "member_of", "set<text>",      ColumnRole::Regular, 0, false},
        { "salted_hash",      "text",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_16[] = {
        {       "role",      "text", ColumnRole::PartitionKey, 0, false},
        {   "resource",      "text",   ColumnRole::Clustering, 0, false},
        {"permissions", "set<text>",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_17[] = {
        {      "session_id",            "uuid", ColumnRole::PartitionKey, 0, false},
        {          "client",            "inet",      ColumnRole::Regular, 0, false},
        {         "command",            "text",      ColumnRole::Regular, 0, false},
        {     "coordinator",            "inet",      ColumnRole::Regular, 0, false},
        {"coordinator_port",             "int",      ColumnRole::Regular, 0, false},
        {        "duration",             "int",      ColumnRole::Regular, 0, false},
        {      "parameters", "map<text, text>",      ColumnRole::Regular, 0, false},
        {         "request",            "text",      ColumnRole::Regular, 0, false},
        {      "started_at",       "timestamp",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_18[] = {
        {    "session_id",     "uuid", ColumnRole::PartitionKey, 0, false},
        {      "event_id", "timeuuid",   ColumnRole::Clustering, 0, false},
        {      "activity",     "text",      ColumnRole::Regular, 0, false},
        {        "source",     "inet",      ColumnRole::Regular, 0, false},
        {"source_elapsed",      "int",      ColumnRole::Regular, 0, false},
        {   "source_port",      "int",      ColumnRole::Regular, 0, false},
        {        "thread",     "text",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_19[] = {
        {      "keyspace_name",   "text", ColumnRole::PartitionKey, 0, false},
        {         "table_name",   "text",   ColumnRole::Clustering, 0, false},
        {        "range_start",   "text",   ColumnRole::Clustering, 1, false},
        {          "range_end",   "text",   ColumnRole::Clustering, 2, false},
        {"mean_partition_size", "bigint",      ColumnRole::Regular, 0, false},
        {   "partitions_count", "bigint",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_20[] = {
        { "name", "text", ColumnRole::PartitionKey, 0, false},
        {"value", "text",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_21[] = {
        {"keyspace_name", "text", ColumnRole::PartitionKey, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_22[] = {
        {"keyspace_name", "text", ColumnRole::PartitionKey, 0, false},
        {   "table_name", "text",   ColumnRole::Clustering, 0, false},
        {      "comment", "text",      ColumnRole::Regular, 0, false},
    };
    inline constexpr ColumnSpec COLUMNS_23[] = {
        {    "keyspace_name", "text", ColumnRole::PartitionKey, 0, false},
        {       "table_name", "text",   ColumnRole::Clustering, 0, false},
        {      "column_name", "text",   ColumnRole::Clustering, 1, false},
        { "clustering_order", "text",      ColumnRole::Regular, 0, false},
        {"column_name_bytes", "blob",      ColumnRole::Regular, 0, false},
        {             "kind", "text",      ColumnRole::Regular, 0, false},
        {         "position",  "int",      ColumnRole::Regular, 0, false},
        {             "type", "text",      ColumnRole::Regular, 0, false},
    };

    inline constexpr TableSpec TABLES[] = {
        {        "system_schema",        "keyspaces", false,  {171, 172, 86, 130, 222, 166, 49, 197, 181, 53, 179, 214, 207, 253, 15, 182},  COLUMNS_0,  3},
        {        "system_schema",           "tables", false,     {175, 221, 251, 157, 188, 30, 48, 104, 128, 86, 238, 214, 195, 2, 186, 9},  COLUMNS_1, 25},
        {        "system_schema",          "columns", false,     {36, 16, 28, 37, 162, 174, 58, 247, 135, 193, 180, 14, 225, 172, 163, 63},  COLUMNS_2,  8},
        {        "system_schema",  "dropped_columns", false,  {94, 117, 131, 181, 243, 244, 58, 241, 154, 57, 183, 225, 214, 245, 241, 31},  COLUMNS_3,  6},
        {        "system_schema",          "indexes", false,        {15, 235, 87, 172, 49, 31, 56, 47, 186, 109, 144, 36, 211, 5, 112, 47},  COLUMNS_4,  5},
        {        "system_schema",         "triggers", false,         {77, 247, 11, 102, 107, 5, 50, 81, 149, 161, 50, 181, 64, 5, 253, 72},  COLUMNS_5,  4},
        {        "system_schema",            "types", false,      {90, 139, 28, 168, 102, 2, 63, 119, 160, 69, 146, 115, 211, 8, 145, 122},  COLUMNS_6,  4},
        {        "system_schema",            "views", false,     {151, 134, 172, 28, 221, 88, 50, 1, 167, 205, 173, 85, 100, 16, 201, 133},  COLUMNS_7, 26},
        {        "system_schema",        "functions", false,     {150, 72, 155, 121, 128, 190, 62, 20, 167, 1, 102, 160, 185, 21, 148, 80},  COLUMNS_8,  8},
        {        "system_schema",       "aggregates", false,       {146, 76, 85, 135, 46, 58, 52, 91, 177, 12, 18, 243, 124, 27, 168, 149},  COLUMNS_9,  8},
        {        "system_schema",   "plexdb_storage", false,      {100, 179, 173, 58, 121, 143, 54, 8, 163, 109, 212, 57, 14, 97, 98, 228}, COLUMNS_10,  6},
        {               "system",            "local",  true,     {122, 213, 67, 146, 188, 221, 53, 166, 132, 23, 78, 4, 120, 96, 179, 119}, COLUMNS_11, 19},
        {               "system",            "peers", false,       {55, 247, 26, 202, 125, 194, 56, 59, 167, 6, 114, 82, 138, 240, 77, 79}, COLUMNS_12,  9},
        {               "system",         "peers_v2", false,      {196, 50, 95, 187, 142, 94, 59, 175, 189, 7, 15, 146, 80, 237, 129, 142}, COLUMNS_13, 12},
        {               "system",        "IndexInfo", false,    {159, 92, 99, 116, 212, 133, 50, 41, 154, 10, 80, 148, 175, 154, 209, 227}, COLUMNS_14,  3},
        {          "system_auth",            "roles", false,     {91, 197, 40, 2, 222, 37, 53, 237, 174, 171, 24, 142, 236, 235, 176, 144}, COLUMNS_15,  5},
        {          "system_auth", "role_permissions", false, {58, 251, 231, 159, 33, 148, 49, 167, 173, 215, 245, 171, 144, 216, 236, 156}, COLUMNS_16,  3},
        {        "system_traces",         "sessions",  true,       {197, 233, 159, 22, 134, 119, 57, 20, 177, 126, 150, 6, 19, 81, 35, 69}, COLUMNS_17,  9},
        {        "system_traces",           "events",  true,     {136, 38, 232, 233, 225, 106, 55, 40, 135, 83, 59, 193, 252, 113, 60, 37}, COLUMNS_18,  7},
        {               "system",   "size_estimates", false,     {97, 143, 129, 123, 0, 95, 54, 120, 184, 164, 83, 243, 147, 11, 142, 134}, COLUMNS_19,  6},
        {         "system_views",         "settings",  true,         {90, 223, 202, 219, 68, 7, 60, 31, 185, 126, 50, 39, 53, 8, 144, 115}, COLUMNS_20,  2},
        {"system_virtual_schema",        "keyspaces",  true,     {137, 67, 40, 122, 180, 43, 63, 38, 162, 178, 49, 161, 168, 203, 42, 154}, COLUMNS_21,  1},
        {"system_virtual_schema",           "tables",  true,    {222, 139, 41, 87, 61, 225, 53, 112, 135, 147, 109, 203, 206, 46, 93, 110}, COLUMNS_22,  3},
        {"system_virtual_schema",          "columns",  true,       {211, 5, 118, 233, 2, 169, 55, 53, 141, 175, 171, 69, 228, 152, 1, 131}, COLUMNS_23,  8},
    };

    inline constexpr U16 TABLE_COUNT = 24;

    // A WITH option of CREATE and ALTER TABLE: the system_schema.tables column it sets.
    struct TableOptionSpec {
        const char* name;
        U16         column;
        // The default, read as the column's type: text, a number (1 or 0 for a boolean), or a
        // map of text given as its keys and values in turn.
        const char*        default_text;
        F64                default_number;
        const char* const* default_pairs;
        U16                default_pair_count;
        bool               has_min;
        bool               min_exclusive;
        F64                min;
        bool               has_max;
        F64                max;
        const char*        class_package; // prefixed to a class named without a package; empty if none
    };

    inline constexpr const char* TABLE_OPTION_DEFAULT_3[] = {
        "keys",
        "ALL",
        "rows_per_partition",
        "NONE",
    };
    inline constexpr const char* TABLE_OPTION_DEFAULT_6[] = {
        "class",
        "org.apache.cassandra.db.compaction.SizeTieredCompactionStrategy",
        "max_threshold",
        "32",
        "min_threshold",
        "4",
    };
    inline constexpr const char* TABLE_OPTION_DEFAULT_7[] = {
        "chunk_length_in_kb",
        "16",
        "class",
        "org.apache.cassandra.io.compress.LZ4Compressor",
    };

    inline constexpr TableOptionSpec TABLE_OPTIONS[] = {
        {    "additional_write_policy",  2,      "99p",      0.0,                nullptr, 0, false, false,        0, false,         0,                                    ""},
        {        "allow_auto_snapshot",  3,         "",      1.0,                nullptr, 0, false, false,        0, false,         0,                                    ""},
        {     "bloom_filter_fp_chance",  4,         "",     0.01,                nullptr, 0,  true,  true, 6.71e-05,  true,         1,                                    ""},
        {                    "caching",  5,         "",      0.0, TABLE_OPTION_DEFAULT_3, 4, false, false,        0, false,         0,                                    ""},
        {                        "cdc",  6,         "",      0.0,                nullptr, 0, false, false,        0, false,         0,                                    ""},
        {                    "comment",  7,         "",      0.0,                nullptr, 0, false, false,        0, false,         0,                                    ""},
        {                 "compaction",  8,         "",      0.0, TABLE_OPTION_DEFAULT_6, 6, false, false,        0, false,         0, "org.apache.cassandra.db.compaction."},
        {                "compression",  9,         "",      0.0, TABLE_OPTION_DEFAULT_7, 4, false, false,        0, false,         0,   "org.apache.cassandra.io.compress."},
        {           "crc_check_chance", 10,         "",      1.0,                nullptr, 0,  true, false,        0,  true,         1,                                    ""},
        { "dclocal_read_repair_chance", 11,         "",      0.0,                nullptr, 0,  true, false,        0,  true,         1,                                    ""},
        {       "default_time_to_live", 12,         "",      0.0,                nullptr, 0,  true, false,        0,  true, 630720000,                                    ""},
        {                 "extensions", 13,         "",      0.0,                nullptr, 0, false, false,        0, false,         0,                                    ""},
        {           "gc_grace_seconds", 15,         "", 864000.0,                nullptr, 0,  true, false,        0, false,         0,                                    ""},
        {        "incremental_backups", 17,         "",      1.0,                nullptr, 0, false, false,        0, false,         0,                                    ""},
        {         "max_index_interval", 18,         "",   2048.0,                nullptr, 0,  true, false,        1, false,         0,                                    ""},
        {                   "memtable", 19,  "default",      0.0,                nullptr, 0, false, false,        0, false,         0,                                    ""},
        {"memtable_flush_period_in_ms", 20,         "",      0.0,                nullptr, 0,  true, false,        0, false,         0,                                    ""},
        {         "min_index_interval", 21,         "",    128.0,                nullptr, 0,  true, false,        1, false,         0,                                    ""},
        {                "read_repair", 22, "BLOCKING",      0.0,                nullptr, 0, false, false,        0, false,         0,                                    ""},
        {         "read_repair_chance", 23,         "",      0.0,                nullptr, 0,  true, false,        0,  true,         1,                                    ""},
        {          "speculative_retry", 24,      "99p",      0.0,                nullptr, 0, false, false,        0, false,         0,                                    ""},
    };

    inline constexpr const char* OBSOLETE_TABLE_OPTIONS[] = {
        "default_validation",
        "key_validation",
        "row_cache_size",
        "key_cache_size",
        "index_interval",
        "replicate_on_write",
        "populate_io_cache_on_flush",
    };

    // One struct per table: TABLE is its index in TABLES, and each column's enumerator is its slot.
    namespace system {
        struct local {
            static constexpr U16 TABLE = 11;
            enum Column : U16 {
                key,
                bootstrapped,
                broadcast_address,
                broadcast_port,
                cluster_name,
                cql_version,
                data_center,
                host_id,
                listen_address,
                listen_port,
                native_protocol_version,
                partitioner,
                rack,
                release_version,
                rpc_address,
                rpc_port,
                schema_version,
                tokens,
                extensions,
                COLUMN_COUNT,
            };
        };
        struct peers {
            static constexpr U16 TABLE = 12;
            enum Column : U16 {
                peer,
                data_center,
                host_id,
                preferred_ip,
                rack,
                release_version,
                rpc_address,
                schema_version,
                tokens,
                COLUMN_COUNT,
            };
        };
        struct peers_v2 {
            static constexpr U16 TABLE = 13;
            enum Column : U16 {
                peer,
                peer_port,
                data_center,
                host_id,
                native_address,
                native_port,
                preferred_ip,
                preferred_port,
                rack,
                release_version,
                schema_version,
                tokens,
                COLUMN_COUNT,
            };
        };
        struct IndexInfo {
            static constexpr U16 TABLE = 14;
            enum Column : U16 {
                table_name,
                index_name,
                value,
                COLUMN_COUNT,
            };
        };
        struct size_estimates {
            static constexpr U16 TABLE = 19;
            enum Column : U16 {
                keyspace_name,
                table_name,
                range_start,
                range_end,
                mean_partition_size,
                partitions_count,
                COLUMN_COUNT,
            };
        };
    }
    namespace system_schema {
        struct keyspaces {
            static constexpr U16 TABLE = 0;
            enum Column : U16 {
                keyspace_name,
                durable_writes,
                replication,
                COLUMN_COUNT,
            };
        };
        struct tables {
            static constexpr U16 TABLE = 1;
            enum Column : U16 {
                keyspace_name,
                table_name,
                additional_write_policy,
                allow_auto_snapshot,
                bloom_filter_fp_chance,
                caching,
                cdc,
                comment,
                compaction,
                compression,
                crc_check_chance,
                dclocal_read_repair_chance,
                default_time_to_live,
                extensions,
                flags,
                gc_grace_seconds,
                id,
                incremental_backups,
                max_index_interval,
                memtable,
                memtable_flush_period_in_ms,
                min_index_interval,
                read_repair,
                read_repair_chance,
                speculative_retry,
                COLUMN_COUNT,
            };
        };
        struct columns {
            static constexpr U16 TABLE = 2;
            enum Column : U16 {
                keyspace_name,
                table_name,
                column_name,
                clustering_order,
                column_name_bytes,
                kind,
                position,
                type,
                COLUMN_COUNT,
            };
        };
        struct dropped_columns {
            static constexpr U16 TABLE = 3;
            enum Column : U16 {
                keyspace_name,
                table_name,
                column_name,
                dropped_time,
                kind,
                type,
                COLUMN_COUNT,
            };
        };
        struct indexes {
            static constexpr U16 TABLE = 4;
            enum Column : U16 {
                keyspace_name,
                table_name,
                index_name,
                kind,
                options,
                COLUMN_COUNT,
            };
        };
        struct triggers {
            static constexpr U16 TABLE = 5;
            enum Column : U16 {
                keyspace_name,
                table_name,
                trigger_name,
                options,
                COLUMN_COUNT,
            };
        };
        struct types {
            static constexpr U16 TABLE = 6;
            enum Column : U16 {
                keyspace_name,
                type_name,
                field_names,
                field_types,
                COLUMN_COUNT,
            };
        };
        struct views {
            static constexpr U16 TABLE = 7;
            enum Column : U16 {
                keyspace_name,
                view_name,
                additional_write_policy,
                base_table_id,
                base_table_name,
                bloom_filter_fp_chance,
                caching,
                cdc,
                comment,
                compaction,
                compression,
                crc_check_chance,
                dclocal_read_repair_chance,
                default_time_to_live,
                extensions,
                gc_grace_seconds,
                id,
                include_all_columns,
                max_index_interval,
                memtable,
                memtable_flush_period_in_ms,
                min_index_interval,
                read_repair,
                read_repair_chance,
                speculative_retry,
                where_clause,
                COLUMN_COUNT,
            };
        };
        struct functions {
            static constexpr U16 TABLE = 8;
            enum Column : U16 {
                keyspace_name,
                function_name,
                argument_types,
                argument_names,
                body,
                called_on_null_input,
                language,
                return_type,
                COLUMN_COUNT,
            };
        };
        struct aggregates {
            static constexpr U16 TABLE = 9;
            enum Column : U16 {
                keyspace_name,
                aggregate_name,
                argument_types,
                final_func,
                initcond,
                return_type,
                state_func,
                state_type,
                COLUMN_COUNT,
            };
        };
        struct plexdb_storage {
            static constexpr U16 TABLE = 10;
            enum Column : U16 {
                keyspace_name,
                table_name,
                kind,
                name,
                root_page,
                slot,
                COLUMN_COUNT,
            };
        };
    }
    namespace system_traces {
        struct sessions {
            static constexpr U16 TABLE = 17;
            enum Column : U16 {
                session_id,
                client,
                command,
                coordinator,
                coordinator_port,
                duration,
                parameters,
                request,
                started_at,
                COLUMN_COUNT,
            };
        };
        struct events {
            static constexpr U16 TABLE = 18;
            enum Column : U16 {
                session_id,
                event_id,
                activity,
                source,
                source_elapsed,
                source_port,
                thread,
                COLUMN_COUNT,
            };
        };
    }
    namespace system_auth {
        struct roles {
            static constexpr U16 TABLE = 15;
            enum Column : U16 {
                role,
                can_login,
                is_superuser,
                member_of,
                salted_hash,
                COLUMN_COUNT,
            };
        };
        struct role_permissions {
            static constexpr U16 TABLE = 16;
            enum Column : U16 {
                role,
                resource,
                permissions,
                COLUMN_COUNT,
            };
        };
    }
    namespace system_views {
        struct settings {
            static constexpr U16 TABLE = 20;
            enum Column : U16 {
                name,
                value,
                COLUMN_COUNT,
            };
        };
    }
    namespace system_virtual_schema {
        struct keyspaces {
            static constexpr U16 TABLE = 21;
            enum Column : U16 {
                keyspace_name,
                COLUMN_COUNT,
            };
        };
        struct tables {
            static constexpr U16 TABLE = 22;
            enum Column : U16 {
                keyspace_name,
                table_name,
                comment,
                COLUMN_COUNT,
            };
        };
        struct columns {
            static constexpr U16 TABLE = 23;
            enum Column : U16 {
                keyspace_name,
                table_name,
                column_name,
                clustering_order,
                column_name_bytes,
                kind,
                position,
                type,
                COLUMN_COUNT,
            };
        };
    }
}
