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
            return type_matches_tag<Null>(value) ? "null"_as : to_str(value, get<cql::type::Basic>(cdtype.value));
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
                    return "("_as + join(parts, ", ") + ")";
                }
                if (type_matches_tag<cql::type::UdtRef>(cdtype.value)) {
                    const cql::type::UDT& udt = *get<cql::type::UdtRef>(cdtype.value).udt;
                    for (U64 i = 0; i < min(v.length, udt.field_names.length); i++) {
                        push_back(parts, udt.field_names[i] + ": " + to_str(v[i].value, udt.field_types[i]));
                    }
                    return "{"_as + join(parts, ", ") + "}";
                }
                const cql::type::Type& element_type = *cql::type::contained_type(cdtype, false);
                for (const auto& element : v) {
                    push_back(parts, to_str(element.value, element_type));
                }
                return "["_as + join(parts, ", ") + "]";
            } else if constexpr (SameAs<T, DynamicTaggedSet<NestedColumnValue>>) {
                const cql::type::Type& element_type = *cql::type::contained_type(cdtype, false);
                for (const auto* element : cql::sorted_set_elements(v, element_type)) {
                    push_back(parts, to_str(element->value, element_type));
                }
                return "{"_as + join(parts, ", ") + "}";
            } else if constexpr (SameAs<T, DynamicTaggedMap<NestedColumnValue, NestedColumnValue>>) {
                const auto& map = get<cql::type::Map>(cdtype.value);
                for (const auto* entry : cql::sorted_map_entries(v, map.key)) {
                    push_back(parts, to_str(entry->first.value, map.key) + ": " + to_str(entry->second.value, map.value));
                }
                return "{"_as + join(parts, ", ") + "}";
            } else {
                return to_str(ColumnValue{v}, get<cql::type::Basic>(cdtype.value));
            }
        });
    }
}

namespace cql {
    ColumnValue text_value(String8 text) {
        return ColumnValue{AutoString8(text)};
    }

    ColumnValue bool_value(bool value) {
        return ColumnValue{U8(value)};
    }

    // ========================================================================
    // typed comparison
    // ========================================================================
    DynamicArray<const NestedColumnValue*> sorted_set_elements(const DynamicTaggedSet<NestedColumnValue>& set, const type::Type& element_type) {
        DynamicArray<const NestedColumnValue*> elements;
        for (const auto& element : set) {
            push_back(elements, &element);
        }
        sort::sort<const NestedColumnValue*, U64>(elements, [&](const NestedColumnValue* a, const NestedColumnValue* b) {
            return compare_typed_values(a->value, b->value, element_type) < 0;
        });
        return elements;
    }

    DynamicArray<const Pair<NestedColumnValue, NestedColumnValue>*> sorted_map_entries(const DynamicTaggedMap<NestedColumnValue, NestedColumnValue>& map, const type::Type& key_type) {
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

    // positions of `length` keys by key, equal ones as given
    static DynamicArray<U64> sorted_positions(U64 length, auto&& key_at, const type::Type& key_type) {
        DynamicArray<U64> positions;
        for (U64 i = 0; i < length; i++) {
            push_back(positions, i);
        }
        sort::sort<U64, U64>(positions, [&](U64 a, U64 b) {
            S32 order = compare_typed_values(key_at(a), key_at(b), key_type);
            return order != 0 ? order < 0 : a < b;
        });
        return positions;
    }

    DynamicTaggedSet<NestedColumnValue> set_of(DynamicArray<NestedColumnValue> elements, const type::Type& element_type) {
        auto key_at = [&](U64 i) -> const ColumnValue& {
            return elements[i].value;
        };
        const DynamicArray<U64>             positions = sorted_positions(elements.length, key_at, element_type);
        DynamicTaggedSet<NestedColumnValue> set;
        for (U64 i = 0; i < positions.length; i++) {
            if (i == 0 || compare_typed_values(key_at(positions[i - 1]), key_at(positions[i]), element_type) != 0) {
                insert(set, elements[positions[i]]);
            }
        }
        return set;
    }

    DynamicTaggedMap<NestedColumnValue, NestedColumnValue> map_of(DynamicArray<Pair<NestedColumnValue, NestedColumnValue>> entries, const type::Type& key_type) {
        auto key_at = [&](U64 i) -> const ColumnValue& {
            return entries[i].first.value;
        };
        const DynamicArray<U64>                                positions = sorted_positions(entries.length, key_at, key_type);
        DynamicTaggedMap<NestedColumnValue, NestedColumnValue> map;
        for (U64 first = 0, last = 0; first < positions.length; first = ++last) {
            while (last + 1 < positions.length && compare_typed_values(key_at(positions[first]), key_at(positions[last + 1]), key_type) == 0) {
                last++;
            }
            insert(map, entries[positions[first]].first, move(entries[positions[last]].second));
        }
        return map;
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
                auto ea = sorted_set_elements(get<DynamicTaggedSet<NestedColumnValue>>(a), t.key);
                auto eb = sorted_set_elements(get<DynamicTaggedSet<NestedColumnValue>>(b), t.key);
                U64  n  = min(ea.length, eb.length);
                for (U64 i = 0; i < n; i++) {
                    if (S32 c = compare_typed_values(ea[i]->value, eb[i]->value, t.key); c != 0) {
                        return c;
                    }
                }
                return ea.length < eb.length ? -1 : (ea.length > eb.length ? 1 : 0);
            } else if constexpr (SameAs<T, type::Map>) {
                auto ea = sorted_map_entries(get<DynamicTaggedMap<NestedColumnValue, NestedColumnValue>>(a), t.key);
                auto eb = sorted_map_entries(get<DynamicTaggedMap<NestedColumnValue, NestedColumnValue>>(b), t.key);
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

    bool contains_element(const ColumnValue& collection, const ColumnValue& element, const type::Type& type, bool keys) {
        auto matches = [&](const NestedColumnValue& held) {
            return !type_matches_tag<Null>(element) && compare_typed_values(held.value, element, type) == 0;
        };
        return visit(collection, [&]<typename T>(const T& held) -> bool {
            if constexpr (SameAs<T, DynamicArray<NestedColumnValue>> || SameAs<T, DynamicTaggedSet<NestedColumnValue>>) {
                for (const auto& e : held) {
                    if (matches(e)) {
                        return true;
                    }
                }
            } else if constexpr (SameAs<T, DynamicTaggedMap<NestedColumnValue, NestedColumnValue>>) {
                for (const auto& entry : held) {
                    if (matches(keys ? entry.first : entry.second)) {
                        return true;
                    }
                }
            }
            return false;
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
            } else if constexpr (SameAs<T, DynamicTaggedSet<NestedColumnValue>> || SameAs<T, DynamicTaggedMap<NestedColumnValue, NestedColumnValue>>) {
                return length(v) == 0;
            } else {
                return false;
            }
        });
    }
}
