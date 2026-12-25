module cql.language.types;

import plexdb.base;
import plexdb.os;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;
import plexdb.dynamic.containers;

using namespace plexdb;

namespace {
    static U64 mix(U64 h, U64 x) {
        h ^= x;
        h *= 0x9e3779b97f4a7c15ULL;
        h ^= h >> 32;
        return h;
    }
}

namespace plexdb {
    U64 hash(const cql::type::List& t) {
        return mix(hash(t.element), static_cast<U64>(t.frozen));
    }

    U64 hash(const cql::type::Set& t) {
        return mix(hash(t.key), static_cast<U64>(t.frozen));
    }

    U64 hash(const cql::type::Map& t) {
        return mix(mix(hash(t.key), hash(t.value)), static_cast<U64>(t.frozen));
    }

    U64 hash(const cql::type::Vector& t) {
        return mix(mix(hash(t.element), static_cast<U64>(t.frozen)), static_cast<U64>(t.count));
    }

    U64 hash(const cql::type::Tuple& t) {
        U64 h = static_cast<U64>(t.frozen);
        for (U64 i = 0; i < t.elements.length; i++) {
            h = mix(h, hash(t.elements[i]));
        }
        return h;
    }

    U64 hash(const cql::type::UDT& t) {
        return mix(plexdb::hash(t.keyspace), plexdb::hash(t.name));
    }

    U64 hash(const cql::type::UdtRef& t) {
        return mix(hash(*t.udt), static_cast<U64>(t.frozen));
    }

    U64 hash(const cql::type::Type& t) {
        return visit(t.value, [&](const auto& v) {
            return hash(v);
        });
    }

    AutoString8 quote_identifier(String8 name) {
        bool plain = name.length > 0 && name.data[0] >= 'a' && name.data[0] <= 'z';
        for (U64 i = 0; i < name.length && plain; i++) {
            char c = name.data[i];
            plain  = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        }
        if (plain) {
            return AutoString8(name);
        }
        AutoString8 quoted = "\""_as;
        for (U64 i = 0; i < name.length; i++) {
            quoted += name.data[i] == '"' ? String8("\"\"") : String8(&name.data[i], 1);
        }
        return quoted + "\"";
    }

    static AutoString8 frozen_if(bool frozen, AutoString8 text) {
        return frozen ? "frozen<"_as + text + ">" : move(text);
    }

    AutoString8 to_str(cql::type::Type cdtype) {
        return visit(cdtype.value, [](const auto& v) -> AutoString8 {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, cql::type::Basic>) {
                return AutoString8(v == cql::type::Basic::varchar ? String8("text") : to_str(v));
            } else if constexpr (SameAs<T, cql::type::List>) {
                return frozen_if(v.frozen, "list<"_as + to_str(v.element) + ">");
            } else if constexpr (SameAs<T, cql::type::Set>) {
                return frozen_if(v.frozen, "set<"_as + to_str(v.key) + ">");
            } else if constexpr (SameAs<T, cql::type::Map>) {
                return frozen_if(v.frozen, "map<"_as + to_str(v.key) + ", " + to_str(v.value) + ">");
            } else if constexpr (SameAs<T, cql::type::Vector>) {
                return "vector<"_as + to_str(v.element) + ", " + to_str(v.count) + ">";
            } else if constexpr (SameAs<T, cql::type::Tuple>) {
                AutoString8 result = "tuple<"_as;
                for (U64 i = 0; i < v.elements.length; i++) {
                    if (i > 0) {
                        result += ", ";
                    }
                    result += String8(to_str(v.elements[i]));
                }
                return frozen_if(true, result + ">");
            } else {
                static_assert(SameAs<T, cql::type::UdtRef>, "unhandled Type variant in to_str");
                return frozen_if(v.frozen, quote_identifier(v.udt->name));
            }
        });
    }

    AutoString8 to_str(const cql::type::ast::Type& t) {
        namespace ast = cql::type::ast;
        return visit(t.value, []<typename T>(const T& v) -> AutoString8 {
            if constexpr (SameAs<T, cql::type::Basic>) {
                return AutoString8(to_str(v));
            } else if constexpr (SameAs<T, ast::ListAst>) {
                return frozen_if(v.frozen, "list<"_as + to_str(v.element) + ">");
            } else if constexpr (SameAs<T, ast::SetAst>) {
                return frozen_if(v.frozen, "set<"_as + to_str(v.key) + ">");
            } else if constexpr (SameAs<T, ast::MapAst>) {
                return frozen_if(v.frozen, "map<"_as + to_str(v.key) + ", " + to_str(v.value) + ">");
            } else if constexpr (SameAs<T, ast::VectorAst>) {
                return "vector<"_as + to_str(v.element) + ", " + to_str(v.count) + ">";
            } else if constexpr (SameAs<T, ast::TupleAst>) {
                AutoString8 result = "tuple<"_as;
                for (U64 i = 0; i < v.elements.length; i++) {
                    result += i > 0 ? String8(", ") : String8("");
                    result += to_str(v.elements[i]);
                }
                return frozen_if(true, result + ">");
            } else {
                static_assert(SameAs<T, ast::UdtRef>, "unhandled ast::Type variant in to_str");
                return frozen_if(v.frozen, AutoString8(v.name));
            }
        });
    }
}

namespace cql::type {
    bool is_integer(Basic t) {
        return t == Basic::tinyint || t == Basic::smallint || t == Basic::int_ || t == Basic::bigint || t == Basic::counter;
    }

    bool is_numeric(Basic t) {
        return is_integer(t) || t == Basic::varint || t == Basic::float_ || t == Basic::double_ || t == Basic::decimal;
    }

    bool is_text(Basic t) {
        return t == Basic::text || t == Basic::varchar || t == Basic::ascii;
    }

    bool is_text(const Type& t) {
        return type_matches_tag<Basic>(t.value) && is_text(get<Basic>(t.value));
    }

    Optional<Basic> as_basic(const Type& t) {
        return type_matches_tag<Basic>(t.value) ? Optional<Basic>{get<Basic>(t.value)} : Optional<Basic>{};
    }

    bool contains_duration(const Type& t) {
        return visit(t.value, [](const auto& v) -> bool {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, Basic>) {
                return v == Basic::duration;
            } else if constexpr (SameAs<T, List> || SameAs<T, Vector>) {
                return contains_duration(v.element);
            } else if constexpr (SameAs<T, Set>) {
                return contains_duration(v.key);
            } else if constexpr (SameAs<T, Map>) {
                return contains_duration(v.key) || contains_duration(v.value);
            } else if constexpr (SameAs<T, Tuple>) {
                for (const auto& e : v.elements) {
                    if (contains_duration(e)) {
                        return true;
                    }
                }
                return false;
            } else {
                static_assert(SameAs<T, UdtRef>, "unhandled type variant");
                for (const auto& f : v.udt->field_types) {
                    if (contains_duration(f)) {
                        return true;
                    }
                }
                return false;
            }
        });
    }

    bool is_counter(const Type& t) {
        return type_matches_tag<Basic>(t.value) && get<Basic>(t.value) == Basic::counter;
    }

    bool is_collection(const Type& t) {
        return type_matches_tag<List>(t.value) || type_matches_tag<Set>(t.value) || type_matches_tag<Map>(t.value);
    }

    bool is_multi_cell(const Type& t) {
        return visit(t.value, [](const auto& v) -> bool {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, List> || SameAs<T, Set> || SameAs<T, Map> || SameAs<T, UdtRef>) {
                return !v.frozen;
            } else {
                return false;
            }
        });
    }

    const Type* contained_type(const Type& t, bool keys) {
        if (type_matches_tag<Map>(t.value)) {
            return keys ? &get<Map>(t.value).key : &get<Map>(t.value).value;
        }
        if (keys) {
            return nullptr;
        }
        if (type_matches_tag<List>(t.value)) {
            return &get<List>(t.value).element;
        }
        if (type_matches_tag<Vector>(t.value)) {
            return &get<Vector>(t.value).element;
        }
        return type_matches_tag<Set>(t.value) ? &get<Set>(t.value).key : nullptr;
    }
}

namespace cql {
    bool type_compatible_for_assignment(type::Basic from, type::Basic to) {
        if (from == to) {
            return true;
        }
        if ((to == type::Basic::text || to == type::Basic::varchar) && from == type::Basic::ascii) {
            return true;
        }
        if ((to == type::Basic::text && from == type::Basic::varchar) || (to == type::Basic::varchar && from == type::Basic::text)) {
            return true;
        }
        return false;
    }
}
