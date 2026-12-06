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

    U64 hash(cql::type::UDT* t) {
        return t == nullptr ? 0_u64 : hash(*t);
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
                static_assert(SameAs<T, cql::type::UDT*>, "unhandled Type variant in to_str");
                assert_true(v != nullptr, "resolved UDT pointer is null");
                return frozen_if(true, quote_identifier(v->name));
            }
        });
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
