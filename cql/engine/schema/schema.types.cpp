module cql.engine.schema.types;

import plexdb.dynamic.containers;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.parsers;

namespace cql::schema {
    Result<type::Type> resolve_type_ast(const UserTypes* types, String8 keyspace, const type::ast::Type& ast) {
        return visit(ast.value, [&](const auto& v) -> Result<type::Type> {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, type::Basic>) {
                return Result<type::Type>{type::create_basic(v)};
            } else if constexpr (SameAs<T, type::ast::ListAst>) {
                auto sub = resolve_type_ast(types, keyspace, v.element);
                if (sub.error != Error::None) {
                    return sub;
                }
                return Result<type::Type>{type::create_list(move(sub.value), v.frozen)};
            } else if constexpr (SameAs<T, type::ast::SetAst>) {
                auto sub = resolve_type_ast(types, keyspace, v.key);
                if (sub.error != Error::None) {
                    return sub;
                }
                return Result<type::Type>{type::create_set(move(sub.value), v.frozen)};
            } else if constexpr (SameAs<T, type::ast::MapAst>) {
                auto key = resolve_type_ast(types, keyspace, v.key);
                if (key.error != Error::None) {
                    return key;
                }
                auto value = resolve_type_ast(types, keyspace, v.value);
                if (value.error != Error::None) {
                    return value;
                }
                return Result<type::Type>{type::create_map(move(key.value), move(value.value), v.frozen)};
            } else if constexpr (SameAs<T, type::ast::VectorAst>) {
                auto sub = resolve_type_ast(types, keyspace, v.element);
                if (sub.error != Error::None) {
                    return sub;
                }
                return Result<type::Type>{type::create_vector(move(sub.value), v.count, v.frozen)};
            } else if constexpr (SameAs<T, type::ast::TupleAst>) {
                DynamicArray<type::Type> elements;
                reserve(elements, v.elements.length);
                for (const auto& e : v.elements) {
                    auto sub = resolve_type_ast(types, keyspace, e);
                    if (sub.error != Error::None) {
                        return sub;
                    }
                    push_back(elements, move(sub.value));
                }
                return Result<type::Type>{type::create_tuple(move(elements), v.frozen)};
            } else {
                static_assert(SameAs<T, type::ast::UdtRef>, "unhandled ast::Type variant in resolve_type_ast");
                thread_local AutoString8 message;
                String8                  named_keyspace = v.keyspace.length > 0 ? String8(v.keyspace) : keyspace;
                if (named_keyspace != keyspace) {
                    message = AutoString8("Statement on keyspace ") + keyspace + " cannot refer to a user type in keyspace " + named_keyspace + "; user types can only be used in the keyspace they are defined in";
                    return Result<type::Type>{{}, Error::InvalidOptions, String8(message)};
                }
                type::UDT* const* found = types != nullptr ? find(types->by_name, String8(v.name)) : nullptr;
                if (found == nullptr) {
                    message = AutoString8("Unknown type ") + named_keyspace + "." + String8(v.name);
                    return Result<type::Type>{{}, Error::MissingType, String8(message)};
                }
                return Result<type::Type>{type::create_udt(*found)};
            }
        });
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
