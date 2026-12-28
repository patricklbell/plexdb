export module cql.prepared;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.dynamic.shared;
import plexdb.tagged_union;

import cql.engine;
import cql.engine.execute.select;
import cql.language.statements;
import cql.language.types;

using namespace plexdb;

export namespace cql::prepared {
    struct BindVariable {
        AutoString8 name;
        type::Type  type;
        // the list of an IN relation, whose elements may be null
        bool in_list = false;

        bool operator==(const BindVariable&) const = default;
    };

    // `bind_variables` are in query-text order, the order bound values arrive in, and each marker of
    // `statement` holds its index among them
    struct ParsedStatement {
        Statement                  statement;
        DynamicArray<BindVariable> bind_variables;
    };

    using ParseResult = TaggedUnion<ParsedStatement, engine::Failure>;

    ParseResult parse(engine::Database& database, String8 query, String8 keyspace);

    // ========================================================================
    // prepared statement cache
    // ========================================================================
    // @note never changes once made, so a request may keep using one the cache has dropped
    struct PreparedStatement {
        U64                        id;
        AutoString8                query;
        AutoString8                keyspace;            // unqualified names resolve against it
        Statement                  statement      = {}; // names qualified
        DynamicArray<BindVariable> bind_variables = {};
        engine::StatementPlan      plan           = {}; // refers to `statement`
        AutoString8                table_keyspace = {};
        AutoString8                table          = {};
        // Bind indices of every partition key component, in partition key order; empty unless
        // each component is bound by exactly one marker.
        DynamicArray<U16> pk_indices = {};
        // a SELECT's result metadata, when it does not depend on the bound values
        Optional<engine::ResultMetadata> result             = {};
        U64                              result_metadata_id = 0;
    };

    using PreparedHandle = Shared<PreparedStatement>;

    constexpr U64 MAX_PREPARED_STATEMENTS = 1024;
    // @note the least recently used entry is evicted past this load factor; clients re-prepare on
    // UNPREPARED.
    constexpr U64 MAX_LIVE_PREPARED_STATEMENTS = MAX_PREPARED_STATEMENTS * 3 / 4;

    struct CachedStatement {
        PreparedHandle statement;
        U64            last_used = 0;
    };

    struct PreparedCache {
        MapFixedChained<U64, CachedStatement, MAX_PREPARED_STATEMENTS> entries;
        U64                                                            uses = 0; // orders `last_used`
    };

    using PrepareResult = TaggedUnion<PreparedHandle, engine::Failure>;

    PrepareResult prepare(PreparedCache& cache, engine::Database& database, String8 query, String8 keyspace);
    // empty when the id is unknown, or a schema change altered what the client was told of its
    // values or results; the client must then prepare again
    PreparedHandle find(PreparedCache& cache, engine::Database& database, U64 id);
}
