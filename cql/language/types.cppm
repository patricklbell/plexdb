export module cql.language.types;

export import cql.column_types;

import plexdb.base;
import plexdb.os;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;
import plexdb.dynamic.containers;

using namespace plexdb;

export namespace cql {
    namespace type {
        // @note a using-declaration: a using-directive would collide with this `type` namespace
        using column_types::Basic;

        struct List;
        struct Set;
        struct Map;
        struct Vector;
        struct Tuple;
        struct UDT;
        struct UdtRef;

        struct Type {
            HybridTaggedUnion<TypeList<Basic>, TypeList<List, Set, Map, Vector, Tuple, UdtRef>> value;

            bool operator==(const Type&) const = default;
        };

        struct List {
            Type element;
            bool frozen;

            bool operator==(const List&) const = default;
        };

        struct Set {
            Type key;
            bool frozen;

            bool operator==(const Set&) const = default;
        };

        struct Map {
            Type key;
            Type value;
            bool frozen;

            bool operator==(const Map&) const = default;
        };

        struct Vector {
            Type element;
            U64  count;
            bool frozen;

            bool operator==(const Vector&) const = default;
        };

        struct Tuple {
            DynamicArray<Type> elements;
            bool               frozen;

            bool operator==(const Tuple&) const = default;
        };

        // @warn the String8 / DynamicArray<String8> fields are non-owning views into the parent
        // UdtStorage's AutoString8 buffers. AutoString8 stores a pointer to a separately-allocated
        // char buffer, so the views remain valid as the owning array grows.
        struct UDT {
            String8               keyspace;
            String8               name;
            DynamicArray<String8> field_names;
            DynamicArray<Type>    field_types;
        };

        // @note by pointer so every column of a user type sees its one definition, as ALTER TYPE ADD
        // requires
        struct UdtRef {
            UDT* udt;
            bool frozen;

            bool operator==(const UdtRef&) const = default;
        };

        inline bool operator==(const UDT& a, const UDT& b) {
            return a.keyspace == b.keyspace && a.name == b.name;
        }

        inline Type create_basic(Basic d) {
            return Type{Basic{d}};
        }
        inline Type create_list(Basic el, bool frozen = false) {
            return Type{
                List{Type{el}, frozen}
            };
        }
        inline Type create_list(Type el, bool frozen = false) {
            return Type{
                List{move(el), frozen}
            };
        }
        inline Type create_set(Basic key, bool frozen = false) {
            return Type{
                Set{Type{key}, frozen}
            };
        }
        inline Type create_set(Type key, bool frozen = false) {
            return Type{
                Set{move(key), frozen}
            };
        }
        inline Type create_map(Basic key, Basic val, bool frozen = false) {
            return Type{
                Map{Type{key}, Type{val}, frozen}
            };
        }
        inline Type create_map(Type key, Type val, bool frozen = false) {
            return Type{
                Map{move(key), move(val), frozen}
            };
        }
        inline Type create_vector(Basic el, U64 count, bool frozen = false) {
            return Type{
                Vector{Type{el}, count, frozen}
            };
        }
        inline Type create_vector(Type el, U64 count, bool frozen = false) {
            return Type{
                Vector{move(el), count, frozen}
            };
        }
        inline Type create_tuple(DynamicArray<Type> elements, bool frozen = false) {
            return Type{
                Tuple{move(elements), frozen}
            };
        }
        inline Type create_udt(UDT* udt, bool frozen = false) {
            assert_true(udt != nullptr, "create_udt requires non-null pointer");
            return Type{
                UdtRef{udt, frozen}
            };
        }

        // ====================================================================
        // types as parsed: a UDT is named, not resolved (see schema::resolve_type_ast)
        // ====================================================================
        bool is_integer(Basic t); // counters included
        bool is_numeric(Basic t);
        bool is_text(Basic t);
        bool is_text(const Type& t);

        // The type, when it is not a collection, vector, tuple or user type.
        Optional<Basic> as_basic(const Type& t);

        // Whether the type is a duration or has one inside.
        bool contains_duration(const Type& t);

        bool is_counter(const Type& t);
        bool is_collection(const Type& t); // a list, set or map
        // Whether a column of the type stores one cell per element or field: a non-frozen collection
        // or user type.
        bool is_multi_cell(const Type& t);

        // What CONTAINS (or with `keys`, CONTAINS KEY) searches a value of type `t` for, or null when
        // it does not apply to `t`.
        const Type* contained_type(const Type& t, bool keys);

        namespace ast {
            struct ListAst;
            struct SetAst;
            struct MapAst;
            struct VectorAst;
            struct TupleAst;
            struct UdtRef;

            struct Type {
                HybridTaggedUnion<TypeList<Basic>, TypeList<ListAst, SetAst, MapAst, VectorAst, TupleAst, UdtRef>> value;

                bool operator==(const Type&) const = default;
            };

            struct ListAst {
                Type element;
                bool frozen;

                bool operator==(const ListAst&) const = default;
            };
            struct SetAst {
                Type key;
                bool frozen;

                bool operator==(const SetAst&) const = default;
            };
            struct MapAst {
                Type key;
                Type value;
                bool frozen;

                bool operator==(const MapAst&) const = default;
            };
            struct VectorAst {
                Type element;
                U64  count;
                bool frozen;

                bool operator==(const VectorAst&) const = default;
            };
            struct TupleAst {
                DynamicArray<Type> elements;
                bool               frozen;

                bool operator==(const TupleAst&) const = default;
            };
            struct UdtRef {
                AutoString8 keyspace; // may be empty (defaulted to current keyspace at resolve time)
                AutoString8 name;
                bool        frozen;

                bool operator==(const UdtRef&) const = default;
            };

            inline Type create_basic(Basic d) {
                return Type{Basic{d}};
            }
            inline Type create_list(Type el, bool frozen = false) {
                return Type{
                    ListAst{move(el), frozen}
                };
            }
            inline Type create_set(Type key, bool frozen = false) {
                return Type{
                    SetAst{move(key), frozen}
                };
            }
            inline Type create_map(Type key, Type val, bool frozen = false) {
                return Type{
                    MapAst{move(key), move(val), frozen}
                };
            }
            inline Type create_vector(Type el, U64 count, bool frozen = false) {
                return Type{
                    VectorAst{move(el), count, frozen}
                };
            }
            inline Type create_tuple(DynamicArray<Type> elements, bool frozen = false) {
                return Type{
                    TupleAst{move(elements), frozen}
                };
            }
            inline Type create_udt_ref(AutoString8 keyspace, AutoString8 name, bool frozen = false) {
                return Type{
                    UdtRef{move(keyspace), move(name), frozen}
                };
            }

        }
    }

    // True when a value asserted as type `from` can be written to a column of type `to`.
    bool type_compatible_for_assignment(type::Basic from, type::Basic to);
}

export namespace plexdb {
    U64 hash(const cql::type::List& t);
    U64 hash(const cql::type::Set& t);
    U64 hash(const cql::type::Map& t);
    U64 hash(const cql::type::Vector& t);
    U64 hash(const cql::type::Tuple& t);
    U64 hash(const cql::type::UDT& t);
    U64 hash(const cql::type::UdtRef& t);
    U64 hash(const cql::type::Type& t);

    // An identifier as CQL spells it: as is when lowercase, double-quoted otherwise.
    AutoString8 quote_identifier(String8 name);

    // The type as Cassandra spells it in system_schema and error messages: frozen collections, user
    // types and every tuple as frozen<...>, user types by their unqualified name.
    AutoString8 to_str(cql::type::Type cdtype);

    // The type as Cassandra spells it in a function's signature: as to_str(cql::type::Type), with
    // user types as the statement wrote them.
    AutoString8 to_str(const cql::type::ast::Type& t);
}
