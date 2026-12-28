export module cql.prepared;

import plexdb.base;
import plexdb.dynamic.containers;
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
        AutoString8                table_keyspace = {};
        AutoString8                table          = {};
        Optional<Statement>        statement      = {}; // names qualified, markers unbound
        DynamicArray<BindVariable> bind_variables = {};
        // Bind indices of every partition key component, in partition key order; empty unless
        // each component is bound by exactly one marker.
        DynamicArray<U16> pk_indices = {};
        // a SELECT's result metadata, when it is known without running the statement
        Optional<engine::ResultMetadata> result             = {};
        U64                              result_metadata_id = 0;
        U64                              schema_version     = 0;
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
    // a copy to bind values into
    ParsedStatement instantiate(const PreparedStatement& prepared);
}
