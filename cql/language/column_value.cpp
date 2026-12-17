module cql.language.column_value;

import plexdb.base;
import plexdb.os;
import plexdb.dynamic.containers;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;
import plexdb.support.sort;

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
            if constexpr (SameAs<T, DynamicArray<cql::column_types::NestedColumnValue>>) {
                if (type_matches_tag<cql::type::Tuple>(cdtype.value)) {
                    const auto& t      = get<cql::type::Tuple>(cdtype.value);
                    AutoString8 result = "("_as;
                    for (U64 i = 0; i < v.length; i++) {
                        if (i > 0) {
                            result = result + ", ";
                        }
                        if (i < t.elements.length) {
                            result = result + to_str(v[i].value, t.elements[i]);
                        }
                    }
                    return result + ")";
                }
                if (type_matches_tag<cql::type::UdtRef>(cdtype.value)) {
                    cql::type::UDT* u      = get<cql::type::UdtRef>(cdtype.value).udt;
                    AutoString8     result = "{"_as;
                    for (U64 i = 0; i < v.length; i++) {
                        if (i > 0) {
                            result = result + ", ";
                        }
                        if (i < u->field_names.length) {
                            result = result + AutoString8(u->field_names[i]) + ": ";
                            result = result + to_str(v[i].value, u->field_types[i]);
                        }
                    }
                    return result + "}";
                }
                bool        is_vec = type_matches_tag<cql::type::Vector>(cdtype.value);
                const auto& elem   = is_vec ? get<cql::type::Vector>(cdtype.value).element : get<cql::type::List>(cdtype.value).element;
                AutoString8 result = "["_as;
                bool        first  = true;
                for (const auto& el : v) {
                    if (!first) {
                        result = result + ", ";
                    }
                    result = result + to_str(el.value, elem);
                    first  = false;
                }
                return result + "]";
            } else if constexpr (SameAs<T, DynamicSet<cql::column_types::NestedColumnValue>>) {
                AutoString8 result = "{"_as;
                bool        first  = true;
                for (auto it = v.begin(); it != v.end(); ++it) {
                    if (!first) {
                        result = result + ", ";
                    }
                    result = result + to_str((*it).value, get<cql::type::Set>(cdtype.value).key);
                    first  = false;
                }
                return result + "}";
            } else if constexpr (SameAs<T, DynamicMap<cql::column_types::NestedColumnValue, cql::column_types::NestedColumnValue>>) {
                const auto& m      = get<cql::type::Map>(cdtype.value);
                AutoString8 result = "{"_as;
                bool        first  = true;
                for (auto it = v.begin(); it != v.end(); ++it) {
                    if (!first) {
                        result = result + ", ";
                    }
                    result = result + to_str((*it).first.value, m.key);
                    result = result + ": ";
                    result = result + to_str((*it).second.value, m.value);
                    first  = false;
                }
                return result + "}";
            } else {
                return to_str(cql::column_types::ColumnValue{v}, get<cql::type::Basic>(cdtype.value));
            }
        });
    }
}

namespace cql {
    // ========================================================================
    // typed comparison
    // ========================================================================
    // @note a non-template swap resolves the std::swap / plexdb::swap ambiguity cpp-sort hits
    template<typename T>
    struct SortRef {
        const T* ptr;

        friend void swap(SortRef& a, SortRef& b) noexcept {
            const T* t = a.ptr;
            a.ptr      = b.ptr;
            b.ptr      = t;
        }
    };

    template<typename T, typename Less>
    static DynamicArray<const T*> sorted_refs(DynamicArray<SortRef<T>>& refs, Less less) {
        support::sort::sort<SortRef<T>, U64>(TArrayView<SortRef<T>, U64>(refs.ptr, refs.length), [&](const SortRef<T>& a, const SortRef<T>& b) {
            return less(*a.ptr, *b.ptr);
        });
        DynamicArray<const T*> out;
        reserve(out, refs.length);
        for (const auto& r : refs) {
            push_back(out, r.ptr);
        }
        return out;
    }

    DynamicArray<const NestedColumnValue*> sorted_set_elements(const DynamicSet<NestedColumnValue>& set, const type::Type& element_type) {
        DynamicArray<SortRef<NestedColumnValue>> refs;
        for (const auto& e : set) {
            push_back(refs, SortRef<NestedColumnValue>{&e});
        }
        return sorted_refs(refs, [&](const NestedColumnValue& a, const NestedColumnValue& b) {
            return compare_typed_values(a.value, b.value, element_type) < 0;
        });
    }

    DynamicArray<const Pair<NestedColumnValue, NestedColumnValue>*> sorted_map_entries(const DynamicMap<NestedColumnValue, NestedColumnValue>& map, const type::Type& key_type) {
        using Entry = Pair<NestedColumnValue, NestedColumnValue>;
        DynamicArray<SortRef<Entry>> refs;
        for (const auto& kv : map) {
            push_back(refs, SortRef<Entry>{&kv});
        }
        return sorted_refs(refs, [&](const Entry& a, const Entry& b) {
            return compare_typed_values(a.first.value, b.first.value, key_type) < 0;
        });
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
}
