export module cql.engine.execute.json;

import plexdb.base;
import plexdb.dynamic.containers;

import cql.language.statements;
import cql.language.types;
import cql.engine.schema;

using namespace plexdb;
using namespace cql::column_types;

// JSON values as INSERT JSON and fromJson() read them: each becomes the CQL term of its receiver's
// type, which then converts like any other term.
export namespace cql::json {
    struct Converted {
        Optional<Term> term;
        AutoString8    error; // why there is no term
    };

    // `text` as a term of type `type`.
    Converted term_from_json(String8 text, const type::Type& type);

    // A tuple's string form, as Cassandra reads a string constant given for a tuple: components
    // separated by ':', with '\:' a literal colon, '@' null, and missing trailing components null.
    Converted term_from_tuple_string(String8 text, const type::Type& tuple);

    struct InsertValues {
        DynamicArray<ColumnName> names;
        DynamicArray<Term>       values;
        AutoString8              error; // empty when the object is valid
    };

    // INSERT JSON's object as the columns it sets. With `missing_as_null`, every other regular or
    // static column is set to null.
    InsertValues insert_values(String8 text, const schema::Table& table, bool missing_as_null);
}
