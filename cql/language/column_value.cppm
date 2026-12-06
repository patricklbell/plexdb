export module cql.language.column_value;

// ColumnValue/NestedColumnValue and the type::Basic-keyed compare/to_str overloads now live in
// cql.column_types (engine-independent — see that module for why). This module re-exports them
// unchanged for existing `import cql.language.column_value;` call sites, and adds only the
// type::Type-aware to_str overload below, which genuinely needs the engine's schema type tree
// (Tuple/UDT/Vector/List element recursion) that cql.column_types deliberately doesn't depend on.
export import cql.column_types;

import plexdb.base;
import plexdb.tagged_union;
import plexdb.dynamic.containers;
import plexdb.dynamic.tagged_union;

import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

export namespace plexdb {
    AutoString8 to_str(const cql::column_types::ColumnValue& value, const cql::type::Type& cdtype);
}

export namespace cql {
    // Cassandra's ordering for a value of `type`: scalars by their type's comparator,
    // lists/vectors/tuples/UDTs field by field (null first), sets by sorted elements and maps by
    // sorted (key, value) entries.
    S32 compare_typed_values(const ColumnValue& a, const ColumnValue& b, const type::Type& type);

    // Set elements / map entries in Cassandra's order (by element / key).
    DynamicArray<const NestedColumnValue*>                          sorted_set_elements(const DynamicSet<NestedColumnValue>& set, const type::Type& element_type);
    DynamicArray<const Pair<NestedColumnValue, NestedColumnValue>*> sorted_map_entries(const DynamicMap<NestedColumnValue, NestedColumnValue>& map, const type::Type& key_type);
}
