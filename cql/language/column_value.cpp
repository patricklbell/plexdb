module cql.language.column_value;

import plexdb.base;
import plexdb.os;
import plexdb.sort;
import plexdb.dynamic.containers;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.column_types;

import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

namespace plexdb {
    AutoString8 to_str(const cql::column_types::ColumnValue& value, const cql::type::Type& cdtype) {
        if (type_matches_tag<cql::type::Basic>(cdtype.value) || type_matches_tag<Null>(value)) {
            return type_matches_tag<Null>(value) ? AutoString8("null") : to_str(value, get<cql::type::Basic>(cdtype.value));
        }
        return visit(value, [&cdtype](auto& v) -> AutoString8 {
            using T = Decay<decltype(v)>;
            DynamicArray<AutoString8> parts;
            if constexpr (SameAs<T, DynamicArray<NestedColumnValue>>) {
                if (type_matches_tag<cql::type::Tuple>(cdtype.value)) {
                    const auto& types = get<cql::type::Tuple>(cdtype.value).elements;
                    for (U64 i = 0; i < min(v.length, types.length); i++) {
                        push_back(parts, to_str(v[i].value, types[i]));
                    }
                    return AutoString8("(") + join(parts, ", ") + ")";
                }
                if (type_matches_tag<cql::type::UdtRef>(cdtype.value)) {
                    const cql::type::UDT& udt = *get<cql::type::UdtRef>(cdtype.value).udt;
                    for (U64 i = 0; i < min(v.length, udt.field_names.length); i++) {
                        push_back(parts, udt.field_names[i] + ": " + to_str(v[i].value, udt.field_types[i]));
                    }
                    return AutoString8("{") + join(parts, ", ") + "}";
                }
                const cql::type::Type& element_type = *cql::type::contained_type(cdtype, false);
                for (const auto& element : v) {
                    push_back(parts, to_str(element.value, element_type));
                }
                return AutoString8("[") + join(parts, ", ") + "]";
            } else if constexpr (SameAs<T, DynamicSet<NestedColumnValue>>) {
                const cql::type::Type& element_type = *cql::type::contained_type(cdtype, false);
                for (const auto* element : cql::sorted_set_elements(v, element_type)) {
                    push_back(parts, to_str(element->value, element_type));
                }
                return AutoString8("{") + join(parts, ", ") + "}";
            } else if constexpr (SameAs<T, DynamicMap<NestedColumnValue, NestedColumnValue>>) {
                const auto& map = get<cql::type::Map>(cdtype.value);
                for (const auto* entry : cql::sorted_map_entries(v, map.key)) {
                    push_back(parts, to_str(entry->first.value, map.key) + ": " + to_str(entry->second.value, map.value));
                }
                return AutoString8("{") + join(parts, ", ") + "}";
            } else {
                return to_str(ColumnValue{v}, get<cql::type::Basic>(cdtype.value));
            }
        });
    }
}

namespace cql {
    // ========================================================================
    // typed comparison
    // ========================================================================
    DynamicArray<const NestedColumnValue*> sorted_set_elements(const DynamicSet<NestedColumnValue>& set, const type::Type& element_type) {
        DynamicArray<const NestedColumnValue*> elements;
        for (const auto& element : set) {
            push_back(elements, &element);
        }
        sort::sort<const NestedColumnValue*, U64>(elements, [&](const NestedColumnValue* a, const NestedColumnValue* b) {
            return compare_typed_values(a->value, b->value, element_type) < 0;
        });
        return elements;
    }

    DynamicArray<const Pair<NestedColumnValue, NestedColumnValue>*> sorted_map_entries(const DynamicMap<NestedColumnValue, NestedColumnValue>& map, const type::Type& key_type) {
        using Entry = Pair<NestedColumnValue, NestedColumnValue>;
        DynamicArray<const Entry*> entries;
        for (const auto& entry : map) {
            push_back(entries, &entry);
        }
        sort::sort<const Entry*, U64>(entries, [&](const Entry* a, const Entry* b) {
            return compare_typed_values(a->first.value, b->first.value, key_type) < 0;
        });
        return entries;
    }

    static S32 compare_sequences(const DynamicArray<NestedColumnValue>& a, const DynamicArray<NestedColumnValue>& b, auto&& type_at) {
        U64 n = min(a.length, b.length);
        for (U64 i = 0; i < n; i++) {
            if (S32 c = compare_typed_values(a[i].value, b[i].value, type_at(i)); c != 0) {
                return c;
            }
        }
        return a.length < b.length ? -1 : (a.length > b.length ? 1 : 0);
    }

    S32 compare_typed_values(const ColumnValue& a, const ColumnValue& b, const type::Type& type) {
        const bool a_null = type_matches_tag<Null>(a);
        const bool b_null = type_matches_tag<Null>(b);
        if (a_null || b_null) {
            return a_null == b_null ? 0 : (a_null ? -1 : 1);
        }
        return visit(type.value, [&](const auto& t) -> S32 {
            using T = RemoveCVRef<decltype(t)>;
            if constexpr (SameAs<T, type::Basic>) {
                return compare_column_value(a, b, t);
            } else if constexpr (SameAs<T, type::List> || SameAs<T, type::Vector>) {
                return compare_sequences(get<DynamicArray<NestedColumnValue>>(a), get<DynamicArray<NestedColumnValue>>(b), [&](U64) -> const type::Type& { return t.element; });
            } else if constexpr (SameAs<T, type::Tuple>) {
                return compare_sequences(get<DynamicArray<NestedColumnValue>>(a), get<DynamicArray<NestedColumnValue>>(b), [&](U64 i) -> const type::Type& { return t.elements[i]; });
            } else if constexpr (SameAs<T, type::UdtRef>) {
                return compare_sequences(get<DynamicArray<NestedColumnValue>>(a), get<DynamicArray<NestedColumnValue>>(b), [&](U64 i) -> const type::Type& { return t.udt->field_types[i]; });
            } else if constexpr (SameAs<T, type::Set>) {
                auto ea = sorted_set_elements(get<DynamicSet<NestedColumnValue>>(a), t.key);
                auto eb = sorted_set_elements(get<DynamicSet<NestedColumnValue>>(b), t.key);
                U64  n  = min(ea.length, eb.length);
                for (U64 i = 0; i < n; i++) {
                    if (S32 c = compare_typed_values(ea[i]->value, eb[i]->value, t.key); c != 0) {
                        return c;
                    }
                }
                return ea.length < eb.length ? -1 : (ea.length > eb.length ? 1 : 0);
            } else if constexpr (SameAs<T, type::Map>) {
                auto ea = sorted_map_entries(get<DynamicMap<NestedColumnValue, NestedColumnValue>>(a), t.key);
                auto eb = sorted_map_entries(get<DynamicMap<NestedColumnValue, NestedColumnValue>>(b), t.key);
                U64  n  = min(ea.length, eb.length);
                for (U64 i = 0; i < n; i++) {
                    if (S32 c = compare_typed_values(ea[i]->first.value, eb[i]->first.value, t.key); c != 0) {
                        return c;
                    }
                    if (S32 c = compare_typed_values(ea[i]->second.value, eb[i]->second.value, t.value); c != 0) {
                        return c;
                    }
                }
                return ea.length < eb.length ? -1 : (ea.length > eb.length ? 1 : 0);
            } else {
                static_assert(!SameAs<T, T>, "missing typed comparison case");
            }
        });
    }

    bool is_stored_as_null(const ColumnValue& value, const type::Type& type) {
        if (type_matches_tag<Null>(value)) {
            return true;
        }
        if (!type::is_multi_cell(type)) {
            return false;
        }
        return visit(value, [](const auto& v) -> bool {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, DynamicArray<NestedColumnValue>>) {
                for (const NestedColumnValue& field : v) {
                    if (!type_matches_tag<Null>(field.value)) {
                        return false;
                    }
                }
                return true;
            } else if constexpr (SameAs<T, DynamicSet<NestedColumnValue>> || SameAs<T, DynamicMap<NestedColumnValue, NestedColumnValue>>) {
                return length(v) == 0;
            } else {
                return false;
            }
        });
    }
}
