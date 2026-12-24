export module cql.engine.execute.json;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.expected;

import cql.language.column_value;
import cql.language.statements;
import cql.language.types;
import cql.engine.schema;

using namespace plexdb;
using namespace cql::column_types;

// JSON as INSERT JSON and fromJson() read it, where each value becomes the CQL term of its
// receiver's type, and as toJson() and SELECT JSON write it.
export namespace cql::json {
    // `text` as a term of type `type`.
    Expected<Term, AutoString8> term_from_json(String8 text, const type::Type& type);

    // A tuple's string form, as Cassandra reads a string constant given for a tuple: components
    // separated by ':', with '\:' a literal colon, '@' null, and missing trailing components null.
    Expected<Term, AutoString8> term_from_tuple_string(String8 text, const type::Type& tuple);

    // The columns and values an INSERT JSON's object sets. With `missing_as_null`, every other regular
    // or static column is set to null.
    Expected<Insert::NamesValues, AutoString8> parse_inserted_object(String8 text, const schema::Table& table, bool missing_as_null);

    AutoString8 to_json(const ColumnValue& v, const type::Type& t);
    // `s` as a JSON string.
    AutoString8 quote(String8 s);
    // A column or field name as SELECT JSON keys it, before quote(): in double quotes when it is
    // case-sensitive.
    AutoString8 column_key(String8 name);
}
