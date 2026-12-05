export module cql.prepared;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.tagged_union;

import cql.engine;
import cql.engine.language.statements;
import cql.engine.language.types;

using namespace plexdb;

// ============================================================================
// prepared
//   Turns a request's query text into a statement the engine executes: parsed, its bind variables
//   typed from the schema, its table names qualified with the request's keyspace, and its bound
//   values substituted. PREPARE keeps the query text in a cache; EXECUTE parses it again.
// ============================================================================
export namespace cql::prepared {
    struct BindVariable {
        AutoString8 name;
        type::Type  type;
    };

    // A request's statement before its values are bound. `bind_variables` are in query-text order,
    // the order bound values arrive in.
    struct ParsedStatement {
        Statement                  statement;
        DynamicArray<BindVariable> bind_variables;
    };

    using ParseResult = TaggedUnion<ParsedStatement, engine::Failure>;

    ParseResult parse(engine::Database& database, String8 query, String8 keyspace);

    // Substitutes `values` into the statement's bind markers in query-text order.
    Optional<engine::Failure> bind(Statement& statement, DynamicArray<Term>& values);

    // Only INSERT, UPDATE and DELETE belong in a BATCH.
    Optional<engine::Failure> add_to_batch(Batch& batch, Statement statement);

    // ========================================================================
    // prepared statement cache
    // ========================================================================
    struct PreparedStatement {
        AutoString8                query;
        AutoString8                keyspace; // unqualified names resolve against it
        AutoString8                table_keyspace;
        AutoString8                table;
        DynamicArray<BindVariable> bind_variables;
        // Bind indices of every partition key component, in partition key order; empty unless
        // each component is bound by exactly one marker.
        DynamicArray<U16> pk_indices;
        U64               schema_version = 0;
    };

    // @todo determine what the correct strategy is here
    constexpr U64 MAX_PREPARED_STATEMENTS = 1024;
    // @note entries are evicted past this load factor; clients re-prepare on UNPREPARED.
    constexpr U64 MAX_LIVE_PREPARED_STATEMENTS = MAX_PREPARED_STATEMENTS * 3 / 4;

    struct PreparedCache {
        MapFixedChained<U64, PreparedStatement, MAX_PREPARED_STATEMENTS> entries;
        U64                                                              count = 0;
    };

    struct Prepared {
        U64                id        = 0;
        PreparedStatement* statement = nullptr;
    };

    using PrepareResult = TaggedUnion<Prepared, engine::Failure>;

    PrepareResult prepare(PreparedCache& cache, engine::Database& database, String8 query, String8 keyspace);
    // Returns nullptr when the id is unknown or was prepared against an older schema; the client
    // must then re-prepare.
    PreparedStatement* find(PreparedCache& cache, engine::Database& database, U64 id);
    ParseResult        reparse(const PreparedStatement& prepared);
}
