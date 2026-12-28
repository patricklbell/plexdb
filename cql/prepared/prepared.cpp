module;
#include <coroutine>
#include <cstring>
#include <plexdb/support/tracy/tracy.hpp>

module cql.prepared;

import plexdb.os;
import plexdb.dynamic.containers;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;
import plexdb.expected;

import cql.column_types;
import cql.engine.execute.name_resolution;
import cql.engine.schema;
import cql.engine.plan.mutation_plan;
import cql.language.term_text;
import cql.engine.execute.select;
import cql.engine.execute.functions;
import cql.engine.schema.types;
import cql.language;
import cql.parsers;

import xxhash;

using namespace cql::column_types;

namespace cql::prepared {
    using namespace engine;

    // ========================================================================
    // bind variables
    //   Visits every bind marker of a statement in query-text order, the order Cassandra numbers
    //   positional markers in, and gives each its index and type.
    // ========================================================================
    struct BindWalker {
        const schema::Schema&      schema;
        String8                    keyspace;
        const schema::Table*       tbl       = nullptr;
        DynamicArray<BindVariable> variables = {};
        AutoString8                error{""};         // a marker cannot be typed (unknown column, uninferable position)
        AutoString8                missing_table{""}; // set when a referenced table does not exist

        void fail(AutoString8&& message) {
            if (error.length == 0) {
                error = move(message);
            }
        }

        type::Type unknown() const {
            return type::create_basic(type::Basic::blob);
        }

        type::Type column_type(String8 col) {
            if (tbl == nullptr) {
                return unknown();
            }
            if (Optional<U64> ci = schema::find_column(*tbl, col); ci) {
                return tbl->cols[*ci].type;
            }
            fail(AutoString8("Undefined column name ") + col);
            return unknown();
        }

        void found(BindMarker& m, const type::Type& t, String8 name) {
            m.index = U32(variables.length);
            push_back(variables, BindVariable{.name = m.identifier.length ? m.identifier : AutoString8(name), .type = t, .in_list = starts_with(name, "in(")});
        }

        static AutoString8 normalized_function_name(const AutoString8& name) {
            AutoString8 lowered = name;
            to_lowercase_inplace(lowered);
            return lowered;
        }

        // resolves a call from its arguments' types, which a bind marker then takes from its
        // parameter; its return type is empty when the call does not resolve
        Optional<type::Type> resolve_call(const FunctionCall& call, DynamicArray<type::Type>& parameters) {
            DynamicArray<functions::Argument> args;
            for (const Term& arg : call.arguments) {
                functions::Argument a{.type = {}, .literal = nullptr, .text = {}};
                if (type_matches_tag<FunctionCall>(arg.value)) {
                    DynamicArray<type::Type> nested;
                    a.type = resolve_call(get<FunctionCall>(arg.value), nested);
                    if (!a.type) {
                        return {};
                    }
                } else if (type_matches_tag<TypeHint>(arg.value)) {
                    auto r = schema::resolve_type_ast(schema, keyspace, get<TypeHint>(arg.value).type);
                    if (r.error == schema::Error::None) {
                        a.type = r.value;
                    }
                } else if (type_matches_tag<Literal>(arg.value)) {
                    a.literal = &get<Literal>(arg.value);
                } else if (type_matches_tag<ArithmeticOperation>(arg.value)) {
                    // a negated constant has the constant's type
                    const auto& op = get<ArithmeticOperation>(arg.value).value;
                    if (type_matches_tag<UnaryMinusArithmeticOperation>(op) && type_matches_tag<Literal>(get<UnaryMinusArithmeticOperation>(op).operand.value)) {
                        a.literal = &get<Literal>(get<UnaryMinusArithmeticOperation>(op).operand.value);
                    }
                }
                push_back(args, move(a));
            }
            auto resolved = functions::resolve(call.identifier, {args.ptr, args.length}, tbl);
            if (!resolved) {
                fail(move(resolved.error()));
                return {};
            }
            parameters = move(resolved->parameters);
            return resolved->return_type;
        }

        // A marker whose type cannot be inferred is rejected rather than guessed.
        void reject_markers_in(Term& term, String8 where) {
            bool has_marker = false;
            visit_markers_untyped(term, has_marker);
            if (has_marker) {
                fail("Cannot infer type for term ? in "_as + where + " (try using a cast to force a type)");
            }
        }

        static void visit_markers_untyped(Term& term, bool& has_marker) {
            visit(term.value, [&](auto& v) {
                using V = RemoveCVRef<decltype(v)>;
                if constexpr (SameAs<V, BindMarker>) {
                    has_marker = true;
                } else if constexpr (SameAs<V, ListOrVectorLiteral> || SameAs<V, TupleLiteral>) {
                    for (auto& e : v.elements) {
                        visit_markers_untyped(e, has_marker);
                    }
                } else if constexpr (SameAs<V, SetLiteral>) {
                    for (auto& e : v.keys) {
                        visit_markers_untyped(e, has_marker);
                    }
                } else if constexpr (SameAs<V, MapLiteral>) {
                    for (auto& kv : v.key_values) {
                        visit_markers_untyped(kv.first, has_marker);
                        visit_markers_untyped(kv.second, has_marker);
                    }
                } else if constexpr (SameAs<V, UdtLiteral>) {
                    for (auto& kv : v.identifier_values) {
                        visit_markers_untyped(kv.second, has_marker);
                    }
                } else if constexpr (SameAs<V, FunctionCall>) {
                    for (auto& a : v.arguments) {
                        visit_markers_untyped(a, has_marker);
                    }
                } else if constexpr (SameAs<V, ArithmeticOperation>) {
                    visit(v.value, [&](auto& op) {
                        using O = RemoveCVRef<decltype(op)>;
                        if constexpr (SameAs<O, BinaryArithmeticOperation>) {
                            visit_markers_untyped(op.lhs, has_marker);
                            visit_markers_untyped(op.rhs, has_marker);
                        } else {
                            visit_markers_untyped(op.operand, has_marker);
                        }
                    });
                } else if constexpr (SameAs<V, TypeHint>) {
                    visit_markers_untyped(v.operand, has_marker);
                }
            });
        }

        // @note a tuple is always frozen, as Cassandra prints it
        static AutoString8 frozen_tuple_text(const type::Type& tt) {
            AutoString8 printed = plexdb::to_str(tt);
            return get<type::Tuple>(tt.value).frozen ? move(printed) : "frozen<"_as + printed + ">";
        }

        static bool too_long(const Term& e, const type::Type& et) {
            return type_matches_tag<TupleLiteral>(e.value) && type_matches_tag<type::Tuple>(et.value) && get<TupleLiteral>(e.value).elements.length > get<type::Tuple>(et.value).elements.length;
        }

        // a collection element that is a tuple literal longer than the element's tuple type
        void check_element(const Term& e, const type::Type& et, const char* kind, const char* role, String8 name) {
            if (too_long(e, et)) {
                fail("Invalid "_as + kind + " literal for " + name + ": " + role + " " + term_text(e) + " is not of type " + frozen_tuple_text(et));
            }
        }

        // Shared by Term and TermWithIdentifiers: the composite (non-marker) variants.
        template<typename V>
        void walk_composite(V& v, const type::Type& t, String8 name) {
            using T = RemoveCVRef<V>;
            if constexpr (SameAs<T, ListOrVectorLiteral>) {
                type::Type  elem = t;
                const char* kind = "list";
                if (type_matches_tag<type::List>(t.value)) {
                    elem = get<type::List>(t.value).element;
                } else if (type_matches_tag<type::Vector>(t.value)) {
                    elem = get<type::Vector>(t.value).element;
                    kind = "vector";
                } else if (type_matches_tag<type::Set>(t.value)) {
                    elem = get<type::Set>(t.value).key;
                    kind = "set";
                }
                for (auto& e : v.elements) {
                    check_element(e, elem, kind, "value", name);
                    walk_term(e, elem, name);
                }
            } else if constexpr (SameAs<T, SetLiteral>) {
                type::Type elem = type_matches_tag<type::Set>(t.value) ? get<type::Set>(t.value).key : t;
                for (auto& e : v.keys) {
                    check_element(e, elem, "set", "value", name);
                    walk_term(e, elem, name);
                }
            } else if constexpr (SameAs<T, MapLiteral>) {
                type::Type kt = t, vt = t;
                if (type_matches_tag<type::Map>(t.value)) {
                    kt = get<type::Map>(t.value).key;
                    vt = get<type::Map>(t.value).value;
                }
                for (auto& kv : v.key_values) {
                    check_element(kv.first, kt, "map", "key", name);
                    check_element(kv.second, vt, "map", "value", name);
                    walk_term(kv.first, kt, name);
                    walk_term(kv.second, vt, name);
                }
            } else if constexpr (SameAs<T, TupleLiteral>) {
                const bool is_tuple = type_matches_tag<type::Tuple>(t.value);
                if (is_tuple && v.elements.length > get<type::Tuple>(t.value).elements.length) {
                    fail("Invalid tuple literal for "_as + name + ": too many elements. Type " + frozen_tuple_text(t) + " expects " + plexdb::to_str(S64(get<type::Tuple>(t.value).elements.length)) + " but got " + plexdb::to_str(S64(v.elements.length)));
                }
                for (U64 i = 0; i < v.elements.length; i++) {
                    type::Type et = unknown();
                    if (is_tuple && i < get<type::Tuple>(t.value).elements.length) {
                        et = get<type::Tuple>(t.value).elements[i];
                        if (too_long(v.elements[i], et)) {
                            fail("Invalid tuple literal for "_as + name + ": component " + plexdb::to_str(S64(i)) + " is not of type " + frozen_tuple_text(et));
                        }
                    } else if (!is_tuple) {
                        fail("Invalid tuple type literal for "_as + name + " of type " + plexdb::to_str(t));
                    }
                    walk_term(v.elements[i], et, name);
                }
            } else if constexpr (SameAs<T, UdtLiteral>) {
                const bool is_udt = type_matches_tag<type::UdtRef>(t.value);
                for (auto& kv : v.identifier_values) {
                    type::Type ft = unknown();
                    if (is_udt) {
                        const type::UDT* udt   = get<type::UdtRef>(t.value).udt;
                        bool             known = false;
                        for (U64 i = 0; i < udt->field_names.length; i++) {
                            if (udt->field_names[i] == String8(kv.first)) {
                                ft    = udt->field_types[i];
                                known = true;
                            }
                        }
                        if (!known) {
                            fail("Unknown field '"_as + String8(kv.first) + "' in value of user defined type " + udt->name);
                        }
                    } else {
                        fail(AutoString8("Invalid user type literal for ") + name);
                    }
                    walk_term(kv.second, ft, name);
                }
            } else if constexpr (SameAs<T, FunctionCall>) {
                DynamicArray<type::Type> parameters;
                AutoString8              lowered = normalized_function_name(v.identifier);
                if (functions::is_from_json(lowered) && v.arguments.length == 1) {
                    walk_term(v.arguments[0], type::create_basic(type::Basic::text), "fromjson(arg0)");
                    return;
                }
                Optional<type::Type> returned = resolve_call(v, parameters);
                if (!returned) {
                    return;
                }
                if (!functions::value_compatible(t, *returned)) {
                    fail("Type error: cannot assign result of function system."_as + normalized_function_name(v.identifier) + " (type " + plexdb::to_str(*returned) + ") to " + name + " (type " + plexdb::to_str(t) + ")");
                    return;
                }
                // @note Cassandra names an argument by its position and function, so it never binds a column
                for (U64 i = 0; i < v.arguments.length; i++) {
                    AutoString8 arg_name = fmt("arg%llu(", (unsigned long long)i) + String8(find(String8(lowered), '.') ? "" : "system.") + lowered + ")";
                    walk_term(v.arguments[i], parameters[i], arg_name);
                }
            } else if constexpr (SameAs<T, ArithmeticOperation>) {
                visit(v.value, [&](auto& op) {
                    using O = RemoveCVRef<decltype(op)>;
                    if constexpr (SameAs<O, BinaryArithmeticOperation>) {
                        walk_term(op.lhs, t, name);
                        walk_term(op.rhs, t, name);
                    } else {
                        walk_term(op.operand, t, name);
                    }
                });
            } else if constexpr (SameAs<T, TypeHint>) {
                type::Type hinted = unknown();
                auto       r      = schema::resolve_type_ast(schema, keyspace, v.type);
                if (r.error != schema::Error::None) {
                    fail(AutoString8("Invalid type hint for ") + name);
                } else {
                    hinted = r.value;
                }
                walk_term(v.operand, hinted, name);
            }
        }

        void walk_term(Term& term, const type::Type& t, String8 name) {
            if (type_matches_tag<Literal>(term.value) && get<Literal>(term.value).invalid != nullptr) {
                fail(AutoString8(get<Literal>(term.value).invalid));
                return;
            }
            if (type_matches_tag<BindMarker>(term.value)) {
                found(get<BindMarker>(term.value), t, name);
                return;
            }
            visit(term.value, [&](auto& v) {
                using V = RemoveCVRef<decltype(v)>;
                if constexpr (!SameAs<V, BindMarker> && !SameAs<V, Literal> && !SameAs<V, ColumnValue>) {
                    walk_composite(v, t, name);
                }
            });
        }

        void walk_twi(TermWithIdentifiers& twi, const type::Type& t, String8 name) {
            if (type_matches_tag<BindMarker>(twi.value)) {
                found(get<BindMarker>(twi.value), t, name);
                return;
            }
            visit(twi.value, [&](auto& v) {
                using V = RemoveCVRef<decltype(v)>;
                if constexpr (SameAs<V, TOIArithmeticOperation>) {
                    visit(v.value, [&](auto& op) {
                        using O = RemoveCVRef<decltype(op)>;
                        if constexpr (SameAs<O, TOIBinaryArithmetic>) {
                            walk_twi(op.lhs, t, name);
                            walk_twi(op.rhs, t, name);
                        } else {
                            walk_twi(op.operand, t, name);
                        }
                    });
                } else if constexpr (!SameAs<V, BindMarker> && !SameAs<V, Literal> && !SameAs<V, AutoString8>) {
                    walk_composite(v, t, name);
                }
            });
        }

        void walk_using(DynamicArray<UpdateParameter>& params) {
            for (auto& p : params) {
                if (type_matches_tag<BindMarker>(p.value)) {
                    const bool ts = p.kind == UpdateParameter::Kind::TIMESTAMP;
                    found(get<BindMarker>(p.value), type::create_basic(ts ? type::Basic::bigint : type::Basic::int_), ts ? "[timestamp]" : "[ttl]");
                }
            }
        }

        void walk_limit(TaggedUnion<S64, BindMarker>& limit, String8 name) {
            if (type_matches_tag<BindMarker>(limit)) {
                found(get<BindMarker>(limit), type::create_basic(type::Basic::int_), name);
            }
        }

        // the type of a list index or map key, or of an element or value; `col` itself when it has
        // none
        static type::Type element_type(const type::Type& col, bool want_key) {
            if (want_key && (type_matches_tag<type::List>(col.value) || type_matches_tag<type::Vector>(col.value))) {
                return type::create_basic(type::Basic::int_);
            }
            const type::Type* contained = type::contained_type(col, want_key && type_matches_tag<type::Map>(col.value));
            return contained != nullptr ? *contained : col;
        }

        // col[sub] or col.field target of an assignment, condition or deletion.
        type::Type walk_selection(SimpleSelection& sel) {
            String8    col   = String8(sel.column.identifier);
            type::Type col_t = column_type(col);
            if (!sel.access) {
                return col_t;
            }
            if (type_matches_tag<SimpleSelection::Subscript>(*sel.access)) {
                walk_term(get<SimpleSelection::Subscript>(*sel.access).index, element_type(col_t, true), String8(AutoString8("key(") + col + ")"));
                return element_type(col_t, false);
            }
            const auto& field = get<SimpleSelection::FieldAccess>(*sel.access).field;
            if (type_matches_tag<type::UdtRef>(col_t.value)) {
                const type::UDT* udt = get<type::UdtRef>(col_t.value).udt;
                for (U64 i = 0; i < udt->field_names.length; i++) {
                    if (udt->field_names[i] == String8(field)) {
                        return udt->field_types[i];
                    }
                }
            }
            return unknown();
        }

        static AutoString8 joined_names(const DynamicArray<ColumnName>& cols) {
            AutoString8 out{"("};
            for (U64 i = 0; i < cols.length; i++) {
                if (i > 0) {
                    append(out, ",");
                }
                append(out, String8(cols[i].identifier));
            }
            append(out, ")");
            return out;
        }

        void walk_where(WhereClause& where) {
            for (auto& relation : where.relations) {
                visit(relation.value, [&](auto& rel) {
                    using R = RemoveCVRef<decltype(rel)>;
                    if constexpr (SameAs<R, WhereClause::ColumnExpressionRelation>) {
                        String8    col   = String8(rel.column.identifier);
                        type::Type col_t = column_type(col);
                        if (rel.operator_ == Operator::is_not && tbl != nullptr && schema::find_column(*tbl, col)) {
                            fail(AutoString8(col) + " IS NOT NULL is only supported in materialized view creation");
                        }
                        if (rel.operator_ == Operator::in) {
                            if (type_matches_tag<BindMarker>(rel.value.value)) {
                                found(get<BindMarker>(rel.value.value), type::create_list(col_t), String8(AutoString8("in(") + col + ")"));
                            } else if (type_matches_tag<TupleLiteral>(rel.value.value)) {
                                for (auto& e : get<TupleLiteral>(rel.value.value).elements) {
                                    walk_term(e, col_t, col);
                                }
                            } else {
                                walk_term(rel.value, type::create_list(col_t), col);
                            }
                        } else if (rel.operator_ == Operator::contains) {
                            walk_term(rel.value, element_type(col_t, false), col);
                        } else if (rel.operator_ == Operator::contains_key) {
                            walk_term(rel.value, element_type(col_t, true), col);
                        } else {
                            walk_term(rel.value, col_t, col);
                        }
                    } else if constexpr (SameAs<R, WhereClause::TupleExpressionRelation>) {
                        DynamicArray<type::Type> col_types;
                        for (auto& c : rel.columns) {
                            push_back(col_types, column_type(String8(c.identifier)));
                        }
                        AutoString8 names    = joined_names(rel.columns);
                        auto        tuple_of = [&]() {
                            return type::create_tuple(DynamicArray<type::Type>(col_types), true);
                        };
                        const bool single_bind = rel.values.length == 1 && type_matches_tag<BindMarker>(rel.values[0].value);
                        if (rel.operator_ == Operator::in) {
                            if (single_bind && rel.values_bound_as_list) {
                                found(get<BindMarker>(rel.values[0].value), type::create_list(tuple_of()), String8(AutoString8("in") + String8(names)));
                                return;
                            }
                            for (auto& v : rel.values) {
                                if (type_matches_tag<BindMarker>(v.value)) {
                                    found(get<BindMarker>(v.value), rel.columns.length == 1 ? col_types[0] : tuple_of(), String8(names));
                                } else if (type_matches_tag<TupleLiteral>(v.value)) {
                                    auto& elems = get<TupleLiteral>(v.value).elements;
                                    for (U64 ei = 0; ei < elems.length; ei++) {
                                        walk_term(elems[ei], ei < col_types.length ? col_types[ei] : unknown(), ei < rel.columns.length ? String8(rel.columns[ei].identifier) : String8(names));
                                    }
                                } else {
                                    walk_term(v, col_types.length ? col_types[0] : unknown(), String8(names));
                                }
                            }
                        } else if (single_bind && rel.columns.length > 1) {
                            found(get<BindMarker>(rel.values[0].value), tuple_of(), String8(names));
                        } else {
                            for (U64 vi = 0; vi < rel.values.length; vi++) {
                                walk_term(rel.values[vi], vi < col_types.length ? col_types[vi] : unknown(), vi < rel.columns.length ? String8(rel.columns[vi].identifier) : String8(names));
                            }
                        }
                    } else if constexpr (SameAs<R, WhereClause::TokenRelation>) {
                        if (type_matches_tag<FunctionCall>(rel.value.value)) {
                            auto& call = get<FunctionCall>(rel.value.value);
                            for (U64 ai = 0; ai < call.arguments.length; ai++) {
                                type::Type at = unknown();
                                if (tbl != nullptr && ai < tbl->partition_key_col_indices.length) {
                                    at = tbl->cols[tbl->partition_key_col_indices[ai]].type;
                                } else if (tbl != nullptr) {
                                    fail(fmt("Invalid number of arguments in call to function system.token: %llu required but %llu provided", (unsigned long long)tbl->partition_key_col_indices.length, (unsigned long long)call.arguments.length));
                                }
                                walk_term(call.arguments[ai], at, "partition key token");
                            }
                        } else {
                            walk_term(rel.value, type::create_basic(type::Basic::bigint), "partition key token");
                        }
                    } else if constexpr (SameAs<R, WhereClause::SubscriptedRelation>) {
                        String8    col   = String8(rel.column.identifier);
                        type::Type col_t = column_type(col);
                        walk_term(rel.subscript, element_type(col_t, true), String8(AutoString8("key(") + col + ")"));
                        walk_term(rel.value, element_type(col_t, false), String8(AutoString8("value(") + col + ")"));
                    }
                });
            }
        }

        void walk_if(Optional<IfClause>& if_) {
            if (!if_ || !type_matches_tag<IfConditions>(*if_)) {
                return;
            }
            for (auto& cond : get<IfConditions>(*if_).conditions) {
                type::Type t    = walk_selection(cond.selection);
                String8    name = String8(cond.selection.column.identifier);
                if (cond.op == Operator::contains || cond.op == Operator::contains_key) {
                    t = element_type(t, cond.op == Operator::contains_key);
                }
                if (cond.op != Operator::in) {
                    walk_term(cond.value, t, name);
                } else if (type_matches_tag<TupleLiteral>(cond.value.value)) {
                    for (auto& e : get<TupleLiteral>(cond.value.value).elements) {
                        walk_term(e, t, name);
                    }
                } else if (type_matches_tag<ListOrVectorLiteral>(cond.value.value)) {
                    for (auto& e : get<ListOrVectorLiteral>(cond.value.value).elements) {
                        walk_term(e, t, name);
                    }
                } else {
                    walk_term(cond.value, type::create_list(t), String8("in("_as + name + ")"));
                }
            }
        }

        void use_table(const TableName& name) {
            String8 ks_name = statement_keyspace(name.keyspace_name, keyspace);
            auto    ks      = schema::read_keyspace(schema, ks_name).value;
            tbl             = ks != nullptr ? schema::read_table(*ks, name.table_name).value : nullptr;
            if (tbl == nullptr && missing_table.length == 0) {
                missing_table = AutoString8("unconfigured table ") + String8(name.table_name);
            }
        }

        void walk_insert(Insert& s) {
            use_table(s.table);
            if (type_matches_tag<Insert::NamesValues>(s.insert_clause)) {
                auto& nv = get<Insert::NamesValues>(s.insert_clause);
                for (U64 i = 0; i < nv.values.length; i++) {
                    String8 col = i < nv.names.length ? String8(nv.names[i].identifier) : String8{};
                    walk_term(nv.values[i], i < nv.names.length ? column_type(col) : unknown(), col);
                }
            } else {
                walk_term(get<Insert::JsonClause>(s.insert_clause).value, type::create_basic(type::Basic::text), "[json]");
            }
            walk_using(s.using_parameters);
        }

        void walk_update(Update& s) {
            use_table(s.table);
            walk_using(s.using_parameters);
            for (auto& asgn : s.assignments) {
                String8    col = String8(asgn.target.column.identifier);
                type::Type t   = walk_selection(asgn.target);
                // `m = m - ?` on a map binds the set of keys to remove, not a map.
                if (!asgn.target.access && type_matches_tag<type::Map>(t.value)) {
                    if (auto cf = planner::match_compound_form(asgn.value, col); cf && cf->op == ArithmeticOperator::minus) {
                        t = type::create_set(get<type::Map>(t.value).key);
                    }
                }
                walk_twi(asgn.value, t, asgn.target.access ? String8(AutoString8("value(") + col + ")") : col);
            }
            walk_where(s.where);
            walk_if(s.if_);
        }

        void walk_delete(Delete& s) {
            use_table(s.table);
            for (auto& sel : s.selections) {
                (void)walk_selection(sel);
            }
            walk_using(s.using_parameters);
            walk_where(s.where);
            walk_if(s.if_);
        }

        void walk_selector(Select::Selector& sel) {
            visit(sel.value, [&](auto& v) {
                using V = RemoveCVRef<decltype(v)>;
                if constexpr (SameAs<V, Term>) {
                    const bool typed = type_matches_tag<TypeHint>(v.value) && type_matches_tag<type::Basic>(get<TypeHint>(v.value).type.value);
                    if (!typed) {
                        reject_markers_in(v, "selection clause");
                    } else {
                        walk_term(v, unknown(), "[selection]");
                    }
                } else if constexpr (SameAs<V, Select::Function>) {
                    for (auto& a : v.arguments) {
                        walk_selector(a);
                    }
                } else if constexpr (SameAs<V, Select::Tuple>) {
                    for (auto& element : v.elements) {
                        walk_selector(element);
                    }
                } else if constexpr (SameAs<V, Select::Negation> || SameAs<V, Select::Hint>) {
                    walk_selector(v.operand);
                } else if constexpr (SameAs<V, Select::Arithmetic>) {
                    walk_selector(v.lhs);
                    walk_selector(v.rhs);
                } else if constexpr (SameAs<V, Select::Cast>) {
                    walk_selector(v.column);
                } else if constexpr (SameAs<V, Select::Field>) {
                    walk_selector(v.base);
                } else if constexpr (SameAs<V, Select::Element>) {
                    walk_selector(v.base);
                    type::Type key = unknown();
                    if (type_matches_tag<ColumnName>(v.base.value)) {
                        key = element_type(column_type(String8(get<ColumnName>(v.base.value).identifier)), true);
                    }
                    if (v.from) {
                        walk_term(*v.from, key, "element");
                    }
                    if (v.to) {
                        walk_term(*v.to, key, "element");
                    }
                }
            });
        }

        void walk_select(Select& s) {
            use_table(s.from);
            for (auto& c : s.select.clauses) {
                walk_selector(c.column);
            }
            if (s.where) {
                walk_where(*s.where);
            }
            walk_limit(s.per_partition_limit.value, "[per_partition_limit]");
            walk_limit(s.limit.value, "[limit]");
        }

        void walk(Statement& stmt) {
            visit(stmt.value, [&](auto& s) {
                using T = RemoveCVRef<decltype(s)>;
                if constexpr (SameAs<T, Insert>) {
                    walk_insert(s);
                } else if constexpr (SameAs<T, Update>) {
                    walk_update(s);
                } else if constexpr (SameAs<T, Delete>) {
                    walk_delete(s);
                } else if constexpr (SameAs<T, Select>) {
                    walk_select(s);
                } else if constexpr (SameAs<T, Batch>) {
                    walk_using(s.using_parameters);
                    for (auto& mod : s.statements) {
                        visit(mod.value, [&](auto& m) {
                            using M = RemoveCVRef<decltype(m)>;
                            if constexpr (SameAs<M, Insert>) {
                                walk_insert(m);
                            } else if constexpr (SameAs<M, Update>) {
                                walk_update(m);
                            } else if constexpr (SameAs<M, Delete>) {
                                walk_delete(m);
                            }
                        });
                    }
                }
            });
        }
    };

    using BindVariables = Expected<DynamicArray<BindVariable>, AutoString8>;

    // numbers the markers of `statement`; fails when one cannot be typed
    static BindVariables collect_bind_variables(const schema::Schema& schema, Statement& statement, String8 current_keyspace) {
        BindWalker walker{.schema = schema, .keyspace = current_keyspace};
        walker.walk(statement);
        if (walker.error.length > 0) {
            return Unexpected<AutoString8>{move(walker.error)};
        }
        // @note without markers, planning reports the missing table itself
        if (walker.missing_table.length > 0 && walker.variables.length > 0) {
            return Unexpected<AutoString8>{move(walker.missing_table)};
        }
        return move(walker.variables);
    }

    // ========================================================================
    // prepared statements
    // ========================================================================
    static void qualify_table_name(TableName& name, String8 keyspace) {
        if (!name.keyspace_name && keyspace.length > 0) {
            name.keyspace_name = AutoString8(keyspace);
        }
    }

    static void qualify_statement(Statement& statement, String8 keyspace) {
        visit(statement.value, [&](auto& stmt) {
            using T = RemoveCVRef<decltype(stmt)>;
            if constexpr (SameAs<T, Insert> || SameAs<T, Update> || SameAs<T, Delete>) {
                qualify_table_name(stmt.table, keyspace);
            } else if constexpr (SameAs<T, Select>) {
                qualify_table_name(stmt.from, keyspace);
            } else if constexpr (SameAs<T, Batch>) {
                for (auto& mod : stmt.statements) {
                    visit(mod.value, [&](auto& m) { qualify_table_name(m.table, keyspace); });
                }
            }
        });
    }

    static engine::Failure parse_failure(parsers::ParseResult& parsed) {
        return engine::Failure{
            .kind    = parsed.unsupported ? engine::FailureKind::Invalid : engine::FailureKind::SyntaxError,
            .message = parsed.err.length > 0 ? move(parsed.err) : AutoString8("Failed to parse CQL"),
        };
    }

    static U64 prepared_id_for(String8 query, String8 keyspace) {
        XXHash64 h(0x9E3779B97F4A7C15_u64);
        h.add(keyspace.data, keyspace.length);
        U8 sep = 0;
        h.add(&sep, 1);
        h.add(query.data, query.length);
        // @note 0 is the map sentinel
        return max(h.hash(), U64(1));
    }

    static void evict_least_recently_used(PreparedCache& cache) {
        U64 oldest    = 0;
        U64 last_used = MAX_U64;
        for (const auto& entry : cache.entries) {
            if (entry.second.last_used < last_used) {
                oldest    = entry.first;
                last_used = entry.second.last_used;
            }
        }
        remove(cache.entries, oldest);
    }

    static DynamicArray<U16> partition_key_bind_indices(const schema::Table& tbl, const DynamicArray<BindVariable>& binds) {
        DynamicArray<U16> out;
        for (U64 pk : tbl.partition_key_col_indices) {
            String8 pk_name = tbl.cols[pk].name;
            U64     found   = MAX_U64;
            for (U64 i = 0; i < binds.length; i++) {
                if (binds[i].name == pk_name) {
                    if (found != MAX_U64) {
                        return {};
                    }
                    found = i;
                }
            }
            if (found == MAX_U64 || found > MAX_U16) {
                return {};
            }
            push_back(out, U16(found));
        }
        return out;
    }

    static const TableName* named_table(const Statement& statement) {
        return visit(statement.value, []<typename T>(const T& stmt) -> const TableName* {
            if constexpr (SameAs<T, Insert> || SameAs<T, Update> || SameAs<T, Delete>) {
                return &stmt.table;
            } else if constexpr (SameAs<T, Select>) {
                return &stmt.from;
            } else {
                return nullptr;
            }
        });
    }

    static PrepareResult prepare_against(const schema::Schema& schema, U64 id, String8 query, String8 keyspace) {
        auto parsed = parsers::parse(query);
        if (!parsed.statement) {
            return parse_failure(parsed);
        }
        PreparedHandle     made      = make_shared<PreparedStatement>(id, AutoString8(query), AutoString8(keyspace), move(*parsed.statement));
        PreparedStatement& prepared  = *made;
        BindVariables      variables = collect_bind_variables(schema, prepared.statement, keyspace);
        if (!variables) {
            return invalid(move(variables.error()));
        }
        prepared.bind_variables = move(*variables);
        qualify_statement(prepared.statement, keyspace);
        auto plan = engine::plan_statement(schema, prepared.statement, keyspace);
        if (!plan) {
            return move(plan.error());
        }
        prepared.plan = move(*plan);

        if (const TableName* name = named_table(prepared.statement)) {
            ResolvedTable resolved  = resolve_table(schema, *name, keyspace, Access::Read);
            prepared.table_keyspace = AutoString8(resolved.keyspace_name);
            prepared.table          = AutoString8(name->table_name);
            prepared.pk_indices     = partition_key_bind_indices(*resolved.table, prepared.bind_variables);
        }
        engine::ResultSpec spec{
            .keyspace = "", .table = "", .columns = {nullptr, 0}
        };
        if (type_matches_tag<planner::SelectPlan>(prepared.plan.value)) {
            prepared.result = engine::result_metadata(get<planner::SelectPlan>(prepared.plan.value));
        }
        if (prepared.result) {
            spec = {
                .keyspace = prepared.result->keyspace, .table = prepared.result->table, .columns = {prepared.result->columns.ptr, prepared.result->columns.length}
            };
        }
        prepared.result_metadata_id = engine::result_metadata_id(spec);
        return made;
    }

    static PreparedHandle use(PreparedCache& cache, CachedStatement& entry) {
        entry.last_used = ++cache.uses;
        return entry.statement;
    }

    PrepareResult prepare(PreparedCache& cache, engine::Database& database, String8 query, String8 keyspace) {
        ZoneScopedN("prepared::prepare");
        U64                   id     = prepared_id_for(query, keyspace);
        SchemaPin             pinned = pin_durable(database);
        const schema::Schema& schema = pinned.version->value;

        CachedStatement* cached = plexdb::find(cache.entries, id);
        if (cached != nullptr && (cached->statement->query != query || cached->statement->keyspace != keyspace)) {
            return server_error("Prepared statement id collision");
        }
        if (cached != nullptr && cached->statement->plan.schema_version == schema.version) {
            return use(cache, *cached);
        }
        PrepareResult result = prepare_against(schema, id, query, keyspace);
        if (type_matches_tag<engine::Failure>(result)) {
            return result;
        }
        if (cached == nullptr) {
            if (cache.entries.length >= MAX_LIVE_PREPARED_STATEMENTS) {
                evict_least_recently_used(cache);
            }
            cached = &insert(cache.entries, id);
        }
        cached->statement = get<PreparedHandle>(result);
        return use(cache, *cached);
    }

    PreparedHandle find(PreparedCache& cache, engine::Database& database, U64 id) {
        CachedStatement* cached = id != 0 ? plexdb::find(cache.entries, id) : nullptr;
        if (cached == nullptr) {
            return {};
        }
        SchemaPin                pinned  = pin_durable(database);
        const schema::Schema&    schema  = pinned.version->value;
        const PreparedStatement& current = *cached->statement;
        if (current.plan.schema_version == schema.version) {
            return use(cache, *cached);
        }
        PrepareResult refreshed = prepare_against(schema, id, current.query, current.keyspace);
        if (type_matches_tag<engine::Failure>(refreshed)) {
            return {};
        }
        const PreparedStatement& next = *get<PreparedHandle>(refreshed);
        if (next.bind_variables != current.bind_variables || next.result_metadata_id != current.result_metadata_id) {
            return {};
        }
        cached->statement = get<PreparedHandle>(refreshed);
        return use(cache, *cached);
    }

    // ========================================================================
    // statements that are not prepared
    // ========================================================================
    ParseResult parse(engine::Database& database, String8 query, String8 keyspace) {
        auto parsed = parsers::parse(query);
        if (!parsed.statement) {
            return parse_failure(parsed);
        }
        SchemaPin     schema    = pin_durable(database);
        BindVariables variables = collect_bind_variables(schema.version->value, *parsed.statement, keyspace);
        if (!variables) {
            return invalid(move(variables.error()));
        }
        qualify_statement(*parsed.statement, keyspace);
        return ParsedStatement{.statement = move(*parsed.statement), .bind_variables = move(*variables)};
    }
}
