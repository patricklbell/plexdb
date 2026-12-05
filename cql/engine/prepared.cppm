module;

export module cql.engine.prepared;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.tagged_union;

import cql.engine.catalog;
import cql.engine.result;
import cql.engine.schema;
import cql.engine.statements;

using namespace plexdb;

export namespace cql::engine {
    // Substitutes `bound_values` into the statement's bind markers in query-text order. Returns
    // an error message (empty on success) when the count or a value cannot be placed.
    AutoString8 bind_values_to_statement(Statement& statement, DynamicArray<Term>& bound_values);

    // ========================================================================
    // bind variables
    // ========================================================================
    struct BindCollection {
        DynamicArray<BindVariableSpec> specs;
        AutoString8                    error{""}; // set when a marker cannot be typed (unknown column, uninferable position)
    };

    // Specs for every bind marker in query-text order, typed from the schema.
    BindCollection collect_bind_variables(schema::Schema& schema, const Statement& statement, String8 current_keyspace);

    // ========================================================================
    // prepared statements
    // ========================================================================
    struct Prepared {
        U64            id    = 0;
        PreparedEntry* entry = nullptr;
    };

    using PrepareResult = TaggedUnion<Prepared, Failure>;

    PrepareResult prepare(Catalog& catalog, String8 query, String8 current_keyspace);
    // Returns nullptr when the id is unknown or was prepared against an older schema, in which
    // case the client must re-prepare (UNPREPARED).
    PreparedEntry* try_get_prepared(Catalog& catalog, U64 prepared_id);

    // Fills in the keyspace of every unqualified table reference in a DML statement.
    void qualify_statement(Statement& statement, String8 keyspace);
}
