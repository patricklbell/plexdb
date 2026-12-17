module cql.engine.schema.types;

import plexdb.dynamic.containers;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.parsers;

namespace cql::schema {
    static bool is_unfrozen_udt(const type::Type& t) {
        return type_matches_tag<type::UdtRef>(t.value) && !get<type::UdtRef>(t.value).frozen;
    }

    // Cassandra freezes every user type inside a frozen collection, a tuple or a vector, and rejects
    // an unfrozen one inside an unfrozen collection.
    static Result<type::Type> resolve(const UserTypes* types, String8 keyspace, const type::ast::Type& ast, bool in_frozen) {
        thread_local AutoString8 message;
        // names an unfrozen user type with its keyspace, as Cassandra's message does
        auto element_str = [](const type::Type& t) -> AutoString8 {
            return is_unfrozen_udt(t) ? AutoString8(get<type::UdtRef>(t.value).udt->keyspace) + "." + get<type::UdtRef>(t.value).udt->name : to_str(t);
        };
        auto is_unfrozen_collection = [](const type::Type& t) {
            return (type_matches_tag<type::List>(t.value) && !get<type::List>(t.value).frozen) || (type_matches_tag<type::Set>(t.value) && !get<type::Set>(t.value).frozen) || (type_matches_tag<type::Map>(t.value) && !get<type::Map>(t.value).frozen);
        };
        auto collection = [&](type::Type t, bool frozen, bool unfrozen_element) -> Result<type::Type> {
            bool nested_collection = visit(t.value, [&](const auto& c) -> bool {
                using C = RemoveCVRef<decltype(c)>;
                if constexpr (SameAs<C, type::List>) {
                    return is_unfrozen_collection(c.element);
                } else if constexpr (SameAs<C, type::Set>) {
                    return is_unfrozen_collection(c.key);
                } else if constexpr (SameAs<C, type::Map>) {
                    return is_unfrozen_collection(c.key) || is_unfrozen_collection(c.value);
                } else {
                    return false;
                }
            });
            if (!frozen && nested_collection) {
                message = "Non-frozen collections are not allowed inside collections: "_as + to_str(t);
                return Result<type::Type>{{}, Error::InvalidOptions, String8(message)};
            }
            auto is_duration = [](const type::Type& e) {
                return type_matches_tag<type::Basic>(e.value) && get<type::Basic>(e.value) == type::Basic::duration;
            };
            if (type_matches_tag<type::Map>(t.value) && is_duration(get<type::Map>(t.value).key)) {
                message = "Durations are not allowed as map keys: "_as + to_str(t);
                return Result<type::Type>{{}, Error::InvalidOptions, String8(message)};
            }
            if (type_matches_tag<type::Set>(t.value) && is_duration(get<type::Set>(t.value).key)) {
                message = "Durations are not allowed inside sets: "_as + to_str(t);
                return Result<type::Type>{{}, Error::InvalidOptions, String8(message)};
            }
            if (!frozen && unfrozen_element) {
                AutoString8 printed = visit(t.value, [&](const auto& c) -> AutoString8 {
                    using C = RemoveCVRef<decltype(c)>;
                    if constexpr (SameAs<C, type::List>) {
                        return "list<"_as + element_str(c.element) + ">";
                    } else if constexpr (SameAs<C, type::Set>) {
                        return "set<"_as + element_str(c.key) + ">";
                    } else if constexpr (SameAs<C, type::Map>) {
                        return "map<"_as + element_str(c.key) + ", " + element_str(c.value) + ">";
                    } else {
                        return to_str(t);
                    }
                });
                message             = "Non-frozen UDTs are not allowed inside collections: "_as + printed;
                return Result<type::Type>{{}, Error::InvalidOptions, String8(message)};
            }
            return Result<type::Type>{move(t)};
        };
        return visit(ast.value, [&](const auto& v) -> Result<type::Type> {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, type::Basic>) {
                return Result<type::Type>{type::create_basic(v)};
            } else if constexpr (SameAs<T, type::ast::ListAst>) {
                bool frozen = v.frozen || in_frozen;
                auto sub    = resolve(types, keyspace, v.element, frozen);
                if (sub.error != Error::None) {
                    return sub;
                }
                bool unfrozen = is_unfrozen_udt(sub.value);
                return collection(type::create_list(move(sub.value), v.frozen), frozen, unfrozen);
            } else if constexpr (SameAs<T, type::ast::SetAst>) {
                bool frozen = v.frozen || in_frozen;
                auto sub    = resolve(types, keyspace, v.key, frozen);
                if (sub.error != Error::None) {
                    return sub;
                }
                bool unfrozen = is_unfrozen_udt(sub.value);
                return collection(type::create_set(move(sub.value), v.frozen), frozen, unfrozen);
            } else if constexpr (SameAs<T, type::ast::MapAst>) {
                bool frozen = v.frozen || in_frozen;
                auto key    = resolve(types, keyspace, v.key, frozen);
                if (key.error != Error::None) {
                    return key;
                }
                auto value = resolve(types, keyspace, v.value, frozen);
                if (value.error != Error::None) {
                    return value;
                }
                bool unfrozen = is_unfrozen_udt(key.value) || is_unfrozen_udt(value.value);
                return collection(type::create_map(move(key.value), move(value.value), v.frozen), frozen, unfrozen);
            } else if constexpr (SameAs<T, type::ast::VectorAst>) {
                if (v.count == 0) {
                    return Result<type::Type>{{}, Error::InvalidOptions, "vectors may only have positive dimensions; given 0"};
                }
                auto sub = resolve(types, keyspace, v.element, true);
                if (sub.error != Error::None) {
                    return sub;
                }
                return Result<type::Type>{type::create_vector(move(sub.value), v.count, v.frozen)};
            } else if constexpr (SameAs<T, type::ast::TupleAst>) {
                DynamicArray<type::Type> elements;
                reserve(elements, v.elements.length);
                for (const auto& e : v.elements) {
                    auto sub = resolve(types, keyspace, e, true);
                    if (sub.error != Error::None) {
                        return sub;
                    }
                    push_back(elements, move(sub.value));
                }
                return Result<type::Type>{type::create_tuple(move(elements), v.frozen)};
            } else {
                static_assert(SameAs<T, type::ast::UdtRef>, "unhandled ast::Type variant in resolve_type_ast");
                String8 named_keyspace = v.keyspace.length > 0 ? String8(v.keyspace) : keyspace;
                if (named_keyspace != keyspace) {
                    message = AutoString8("Statement on keyspace ") + keyspace + " cannot refer to a user type in keyspace " + named_keyspace + "; user types can only be used in the keyspace they are defined in";
                    return Result<type::Type>{{}, Error::InvalidOptions, String8(message)};
                }
                type::UDT* const* found = types != nullptr ? find(types->by_name, String8(v.name)) : nullptr;
                if (found == nullptr && v.frozen && v.keyspace.length == 0) {
                    Optional<type::ast::Type> native = parsers::parse_type(String8(v.name));
                    if (native && type_matches_tag<type::Basic>(native->value)) {
                        return Result<type::Type>{{}, Error::InvalidOptions, "frozen<> is only allowed on collections, tuples, and user-defined types"};
                    }
                }
                if (found == nullptr) {
                    message = AutoString8("Unknown type ") + named_keyspace + "." + String8(v.name);
                    return Result<type::Type>{{}, Error::MissingType, String8(message)};
                }
                return Result<type::Type>{type::create_udt(*found, v.frozen || in_frozen)};
            }
        });
    }

    Result<type::Type> resolve_type_ast(const UserTypes* types, String8 keyspace, const type::ast::Type& ast) {
        return resolve(types, keyspace, ast, false);
    }

    Result<type::Type> resolve_type_ast(const Schema& schema, String8 keyspace, const type::ast::Type& ast) {
        Keyspace* ks = read_keyspace(schema, keyspace).value;
        return resolve_type_ast(ks != nullptr && ks->types ? &*ks->types : nullptr, keyspace, ast);
    }

    Result<type::Type> resolve_type_text(const UserTypes* types, String8 keyspace, String8 text) {
        Optional<type::ast::Type> ast = parsers::parse_type(text);
        if (!ast) {
            return Result<type::Type>{{}, Error::SyntaxOptions, "invalid type text"};
        }
        return resolve_type_ast(types, keyspace, *ast);
    }
}
