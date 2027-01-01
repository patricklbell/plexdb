export module cql.language.column_value;

export import cql.column_types;

import plexdb.base;
import plexdb.tagged_union;
import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;

import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

export namespace plexdb {
    // @note sets and maps print in Cassandra's order
    AutoString8 to_str(const cql::column_types::ColumnValue& value, const cql::type::Type& cdtype);
}

export namespace cql {
    ColumnValue text_value(String8 text);
    ColumnValue bool_value(bool value);

    // Cassandra's ordering for a value of `type`: scalars by their type's comparator,
    // lists/vectors/tuples/UDTs field by field (null first), sets by sorted elements and maps by
    // sorted (key, value) entries.
    S32 compare_typed_values(const ColumnValue& a, const ColumnValue& b, const type::Type& type);

    // whether a list, set or map holds `element`, for a map as a value or, with `keys`, as a key.
    // `type` is the element's
    bool contains_element(const ColumnValue& collection, const ColumnValue& element, const type::Type& type, bool keys);

    // whether a column of type `type` stores `value` as null: a null, or a non-frozen collection or
    // user type with no element or field, which holds no cell
    bool is_stored_as_null(const ColumnValue& value, const type::Type& type);

    // A set or map of what a literal lists. Keys that compare equal are one, the first given, and a
    // map keeps the last value given for them.
    DynamicTaggedSet<NestedColumnValue>                    set_of(DynamicArray<NestedColumnValue> elements, const type::Type& element_type);
    DynamicTaggedMap<NestedColumnValue, NestedColumnValue> map_of(DynamicArray<Pair<NestedColumnValue, NestedColumnValue>> entries, const type::Type& key_type);

    // Set elements / map entries in Cassandra's order (by element / key).
    DynamicArray<const NestedColumnValue*>                          sorted_set_elements(const DynamicTaggedSet<NestedColumnValue>& set, const type::Type& element_type);
    DynamicArray<const Pair<NestedColumnValue, NestedColumnValue>*> sorted_map_entries(const DynamicTaggedMap<NestedColumnValue, NestedColumnValue>& map, const type::Type& key_type);
}
