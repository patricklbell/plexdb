module cql.engine.execute.planner;

import plexdb.base;
import plexdb.os;
import plexdb.sort;
import plexdb.dynamic.containers;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.language.column_value;
import cql.engine.execute.evaluator;
import cql.engine.storage.io;
import cql.engine.storage.key;
import cql.engine.schema;
import cql.language.statements;
import cql.language.types;

using namespace plexdb;
using namespace cql::column_types;

namespace cql::planner {
    static Optional<U64> find_key_position(const schema::Table& tbl, const DynamicArray<U64>& key_col_indices, const AutoString8& col_name) {
        String8 name(col_name.c_str, col_name.length);
        for (U64 pos = 0; pos < key_col_indices.length; pos++) {
            if (tbl.cols[key_col_indices[pos]].name == name) {
                return pos;
            }
        }
        return {};
    }

    static Optional<U64> find_pk_position(const schema::Table& tbl, const AutoString8& col_name) {
        return find_key_position(tbl, tbl.partition_key_col_indices, col_name);
    }

    static Optional<U64> find_ck_position(const schema::Table& tbl, const AutoString8& col_name) {
        return find_key_position(tbl, tbl.clustering_key_col_indices, col_name);
    }

    static bool is_null_eval(const Evaluated& eval) {
        if (type_matches_tag<Literal>(eval.value)) {
            return type_matches_tag<Null>(get<Literal>(eval.value).value);
        }
        if (type_matches_tag<ColumnValue>(eval.value)) {
            return type_matches_tag<Null>(get<ColumnValue>(eval.value));
        }
        return false;
    }

    static bool twi_has_column_ref(const TermWithIdentifiers& twi) {
        return visit(twi.value, [](const auto& v) -> bool {
            using T = Decay<decltype(v)>;
            if constexpr (SameAs<T, AutoString8>) {
                return true;
            } else if constexpr (SameAs<T, TOIArithmeticOperation>) {
                return visit(v.value, [](const auto& arith) -> bool {
                    using AT = Decay<decltype(arith)>;
                    if constexpr (SameAs<AT, TOIUnaryMinus>) {
                        return twi_has_column_ref(arith.operand);
                    } else if constexpr (SameAs<AT, TOIBinaryArithmetic>) {
                        return twi_has_column_ref(arith.lhs) || twi_has_column_ref(arith.rhs);
                    } else {
                        return false;
                    }
                });
            } else {
                return false;
            }
        });
    }

    static bool col_is_counter(const schema::Column& col) {
        return type_matches_tag<type::Basic>(col.type.value) && get<type::Basic>(col.type.value) == type::Basic::counter;
    }

    bool table_has_counter(const schema::Table& tbl) {
        for (const auto& col : tbl.cols) {
            if (!col.dropped && col_is_counter(col)) {
                return true;
            }
        }
        return false;
    }

    static bool is_frozen_collection(const type::Type& t) {
        return (type_matches_tag<type::List>(t.value) && get<type::List>(t.value).frozen)
            || (type_matches_tag<type::Set>(t.value) && get<type::Set>(t.value).frozen)
            || (type_matches_tag<type::Map>(t.value) && get<type::Map>(t.value).frozen);
    }

    static bool col_is_collection(const schema::Column& col) {
        const auto& tv = col.type.value;
        return type_matches_tag<type::List>(tv) || type_matches_tag<type::Set>(tv) || type_matches_tag<type::Map>(tv);
    }

    static bool col_is_non_frozen_udt(const schema::Column& col) {
        return type_matches_tag<type::UdtRef>(col.type.value) && !get<type::UdtRef>(col.type.value).frozen;
    }

    // The field's position in a non-frozen user type column, or the error for accessing it.
    static schema::Result<U64> udt_field_position(const schema::Column& col, String8 field, bool deletion, String8 assignment_text) {
        thread_local AutoString8 message;
        if (!type_matches_tag<type::UdtRef>(col.type.value)) {
            message = deletion ? AutoString8("Invalid field deletion operation for non-UDT column ") + col.name
                               : AutoString8("Invalid operation (") + assignment_text + ") for non-UDT column " + col.name;
            return schema::Result<U64>{0, schema::Error::InvalidOptions, String8(message)};
        }
        if (get<type::UdtRef>(col.type.value).frozen) {
            message = deletion ? AutoString8("Frozen UDT column ") + col.name + " does not support field deletion"
                               : AutoString8("Invalid operation (") + assignment_text + ") for frozen UDT column " + col.name;
            return schema::Result<U64>{0, schema::Error::InvalidOptions, String8(message)};
        }
        const type::UDT* udt = get<type::UdtRef>(col.type.value).udt;
        for (U64 i = 0; i < udt->field_names.length; i++) {
            if (udt->field_names[i] == field) {
                return schema::Result<U64>{i};
            }
        }
        message = AutoString8("UDT column ") + col.name + " does not have a field named " + field;
        return schema::Result<U64>{0, schema::Error::InvalidOptions, String8(message)};
    }

    Optional<CompoundForm> match_compound_form(const TermWithIdentifiers& twi, const String8& target_col) {
        if (!type_matches_tag<TOIArithmeticOperation>(twi.value)) {
            return {};
        }
        const auto& arith = get<TOIArithmeticOperation>(twi.value);
        if (!type_matches_tag<TOIBinaryArithmetic>(arith.value)) {
            return {};
        }
        const auto& bin       = get<TOIBinaryArithmetic>(arith.value);
        auto        is_target = [&](const TermWithIdentifiers& side) -> bool {
            if (!type_matches_tag<AutoString8>(side.value)) {
                return false;
            }
            const auto& name = get<AutoString8>(side.value);
            return String8(name.c_str, name.length) == target_col;
        };
        bool lhs_is_target = is_target(bin.lhs);
        bool rhs_is_target = is_target(bin.rhs);
        if (lhs_is_target && !twi_has_column_ref(bin.rhs)) {
            return CompoundForm{bin.op, true, &bin.rhs};
        }
        if (rhs_is_target && !twi_has_column_ref(bin.lhs)) {
            return CompoundForm{bin.op, false, &bin.lhs};
        }
        return {};
    }

    static bool term_is_literal_null(const Term& t) {
        return type_matches_tag<Literal>(t.value) && type_matches_tag<Null>(get<Literal>(t.value).value);
    }

    // @note Unset is only meaningful in INSERT/UPDATE assignment positions, where it
    // means "leave this column unchanged". In a WHERE relation it has no meaning, so
    // Cassandra rejects it as Invalid. The check has to descend through tuple/list/set/
    // map literals because `IN (?, ?, ?)` style binds each `?` as a child element.
    static bool term_contains_unset_binding(const Term& term, const EvalContext& ctx) {
        return visit(term.value, [&](const auto& v) -> bool {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, BindMarker> || SameAs<T, Literal>) {
                Evaluated e = evaluate(term, ctx);
                if (!type_matches_tag<Literal>(e.value)) {
                    return false;
                }
                return type_matches_tag<Unset>(get<Literal>(e.value).value);
            } else if constexpr (SameAs<T, ListOrVectorLiteral> || SameAs<T, TupleLiteral>) {
                for (const auto& e : v.elements) {
                    if (term_contains_unset_binding(e, ctx)) {
                        return true;
                    }
                }
                return false;
            } else if constexpr (SameAs<T, SetLiteral>) {
                for (const auto& e : v.keys) {
                    if (term_contains_unset_binding(e, ctx)) {
                        return true;
                    }
                }
                return false;
            } else if constexpr (SameAs<T, MapLiteral>) {
                for (const auto& p : v.key_values) {
                    if (term_contains_unset_binding(p.first, ctx) || term_contains_unset_binding(p.second, ctx)) {
                        return true;
                    }
                }
                return false;
            } else if constexpr (SameAs<T, FunctionCall>) {
                for (const auto& a : v.arguments) {
                    if (term_contains_unset_binding(a, ctx)) {
                        return true;
                    }
                }
                return false;
            } else {
                return false;
            }
        });
    }

    static bool where_has_unset_binding(const WhereClause& where, const EvalContext& ctx) {
        for (const auto& rel : where.relations) {
            bool hit = visit(rel.value, [&](const auto& r) -> bool {
                using T = RemoveCVRef<decltype(r)>;
                if constexpr (SameAs<T, WhereClause::ColumnExpressionRelation>) {
                    return term_contains_unset_binding(r.value, ctx);
                } else if constexpr (SameAs<T, WhereClause::TupleExpressionRelation>) {
                    for (const auto& val : r.values) {
                        if (term_contains_unset_binding(val, ctx)) {
                            return true;
                        }
                    }
                    return false;
                } else if constexpr (SameAs<T, WhereClause::TokenRelation>) {
                    return term_contains_unset_binding(r.value, ctx);
                } else if constexpr (SameAs<T, WhereClause::SubscriptedRelation>) {
                    return term_contains_unset_binding(r.subscript, ctx) || term_contains_unset_binding(r.value, ctx);
                } else {
                    return false;
                }
            });
            if (hit) {
                return true;
            }
        }
        return false;
    }

    // The error for an unset value inside a tuple or other literal compared with a column, which
    // names its position.
    static Optional<AutoString8> where_nested_literal_error(const WhereClause& where, const schema::Table& tbl, const EvalContext& ctx) {
        for (const auto& rel : where.relations) {
            if (!type_matches_tag<WhereClause::ColumnExpressionRelation>(rel.value)) {
                continue;
            }
            const auto& r = get<WhereClause::ColumnExpressionRelation>(rel.value);
            if (Optional<U64> ci = schema::find_column(tbl, r.column.identifier); ci && r.operator_ != Operator::in) {
                if (Optional<AutoString8> err = nested_literal_error(evaluate(r.value, ctx), tbl.cols[*ci].type, ctx)) {
                    return err;
                }
            }
        }
        return {};
    }

    // @note Cassandra reports counter-specific message for any predicate that
    // compares a counter column to a literal null — match that behavior.
    static bool where_has_null_counter_predicate(const WhereClause& where, const schema::Table& tbl) {
        for (const auto& rel : where.relations) {
            bool hit = visit(rel.value, [&](const auto& r) -> bool {
                using T = RemoveCVRef<decltype(r)>;
                if constexpr (SameAs<T, WhereClause::ColumnExpressionRelation>) {
                    if (!term_is_literal_null(r.value)) {
                        return false;
                    }
                    String8 cname(r.column.identifier.c_str, r.column.identifier.length);
                    for (const auto& col : tbl.cols) {
                        if (!col.dropped && col.name == cname && col_is_counter(col)) {
                            return true;
                        }
                    }
                }
                return false;
            });
            if (hit) {
                return true;
            }
        }
        return false;
    }

    // The primary-key column a relation compares to null, if any.
    static Optional<AutoString8> where_null_key_column(const WhereClause& where, const schema::Table& tbl) {
        for (const auto& rel : where.relations) {
            if (!type_matches_tag<WhereClause::ColumnExpressionRelation>(rel.value)) {
                continue;
            }
            const auto& r = get<WhereClause::ColumnExpressionRelation>(rel.value);
            if (!term_is_literal_null(r.value)) {
                continue;
            }
            Optional<U64> ci = schema::find_column(tbl, r.column.identifier);
            if (ci && tbl.cols[*ci].key_kind != schema::KeyKind::None) {
                return AutoString8(r.column.identifier);
            }
        }
        return {};
    }

    // Cassandra's name for the kind of a constant, as its messages print it.
    static String8 constant_kind(const Literal& lit) {
        return visit(lit.value, [](const auto& v) -> String8 {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, S64> || SameAs<T, VarInt>) {
                return "INTEGER";
            } else if constexpr (SameAs<T, F64>) {
                return "FLOAT";
            } else if constexpr (SameAs<T, AutoString8>) {
                return "STRING";
            } else if constexpr (SameAs<T, bool>) {
                return "BOOLEAN";
            } else if constexpr (SameAs<T, UUID>) {
                return "UUID";
            } else if constexpr (SameAs<T, Duration>) {
                return "DURATION";
            } else {
                return "HEX";
            }
        });
    }

    static AutoString8 constant_text(const Literal& lit) {
        return visit(lit.value, [](const auto& v) -> AutoString8 {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, S64>) {
                return plexdb::to_str(v);
            } else if constexpr (SameAs<T, F64>) {
                return AutoString8(fmt("%g", v));
            } else if constexpr (SameAs<T, AutoString8>) {
                return AutoString8(v);
            } else if constexpr (SameAs<T, bool>) {
                return AutoString8(v ? "true" : "false");
            } else {
                return AutoString8("...");
            }
        });
    }

    static Optional<AutoString8> value_type_error(const Evaluated& eval, String8 name, const type::Type& type, const EvalContext& ctx) {
        if (is_null_eval(eval) || (type_matches_tag<Literal>(eval.value) && type_matches_tag<Unset>(get<Literal>(eval.value).value))) {
            return {};
        }
        if (Optional<AutoString8> nested_error = nested_literal_error(eval, type, ctx)) {
            return nested_error;
        }
        if (io::can_write_evaluated_as_column_value(eval, type, ctx)) {
            return {};
        }
        if (type_matches_tag<Literal>(eval.value)) {
            const Literal& lit = get<Literal>(eval.value);
            return AutoString8("Invalid ") + AutoString8(constant_kind(lit)) + AutoString8(" constant (") + constant_text(lit) + AutoString8(") for \"") + AutoString8(name) + AutoString8("\" of type ") + to_str(type);
        }
        return AutoString8("Invalid value for \"") + AutoString8(name) + AutoString8("\" of type ") + to_str(type);
    }

    static Optional<AutoString8> key_value_type_error(const Evaluated& eval, const schema::Column& col, const EvalContext& ctx) {
        // @note keys are encoded per component with no empty form
        if (col.key_kind != schema::KeyKind::None && type_matches_tag<ColumnValue>(eval.value) && type_matches_tag<Empty>(get<ColumnValue>(eval.value))) {
            return col.key_kind == schema::KeyKind::PartitionKey ? AutoString8("Key may not be empty") : AutoString8("Invalid empty value for clustering column ") + col.name;
        }
        return value_type_error(eval, col.name, col.type, ctx);
    }

    static const char* relation_operator_text(Operator op) {
        switch (op) {
            case Operator::eq:
                return "=";
            case Operator::ne:
                return "!=";
            case Operator::lt:
                return "<";
            case Operator::le:
                return "<=";
            case Operator::gt:
                return ">";
            case Operator::ge:
                return ">=";
            case Operator::in:
                return "IN";
            case Operator::contains:
                return "CONTAINS";
            case Operator::contains_key:
                return "CONTAINS KEY";
            case Operator::is_not:
                return "IS NOT";
            case Operator::like:
                return "LIKE";
        }
        return "?";
    }

    // A multi-column relation must name clustering columns consecutively, in key order.
    static bool tuple_columns_in_key_order(const WhereClause::TupleExpressionRelation& r, const schema::Table& tbl) {
        Optional<U64> previous{};
        for (const auto& column : r.columns) {
            Optional<U64> ci = schema::find_column(tbl, column.identifier);
            if (!ci || tbl.cols[*ci].key_kind != schema::KeyKind::ClusteringKey) {
                return true;
            }
            U64 position = *find_ck_position(tbl, column.identifier);
            if (previous && position != *previous + 1) {
                return false;
            }
            previous = position;
        }
        return true;
    }

    // The restrictions WHERE places on one column, to reject contradictory or repeated ones.
    struct ColumnRestrictions {
        bool equality = false;
        bool start    = false;
        bool end      = false;
    };

    static Optional<AutoString8> add_restriction(ColumnRestrictions& seen, Operator op, String8 name) {
        bool is_equality = op == Operator::eq || op == Operator::in;
        bool is_start    = op == Operator::gt || op == Operator::ge;
        bool is_end      = op == Operator::lt || op == Operator::le;
        if (!is_equality && !is_start && !is_end) {
            return {};
        }
        if ((is_equality && (seen.start || seen.end)) || ((is_start || is_end) && seen.equality)) {
            return AutoString8("Column \"") + AutoString8(name) + AutoString8("\" cannot be restricted by both an equality and an inequality relation");
        }
        if (is_equality && seen.equality) {
            return AutoString8(name) + AutoString8(" cannot be restricted by more than one relation if it includes an Equal");
        }
        if ((is_start && seen.start) || (is_end && seen.end)) {
            return AutoString8("More than one restriction was found for the ") + AutoString8(is_start ? "start" : "end") + AutoString8(" bound on ") + AutoString8(name);
        }
        seen.equality |= is_equality;
        seen.start |= is_start;
        seen.end |= is_end;
        return {};
    }

    // Rejects relations on unknown columns, multi-column relations on other than clustering
    // columns, contradictory or repeated restrictions on a column, and multi-column slices that
    // do not follow an equality-restricted clustering prefix.
    static Optional<AutoString8> where_restriction_error(const WhereClause& where, const schema::Table& tbl) {
        DynamicArray<ColumnRestrictions> seen;
        resize(seen, tbl.cols.length);
        auto undefined = [](const AutoString8& name) {
            return AutoString8("Undefined column name ") + name;
        };
        for (const auto& rel : where.relations) {
            if (type_matches_tag<WhereClause::ColumnExpressionRelation>(rel.value)) {
                const auto&   r  = get<WhereClause::ColumnExpressionRelation>(rel.value);
                Optional<U64> ci = schema::find_column(tbl, r.column.identifier);
                if (!ci) {
                    return undefined(r.column.identifier);
                }
                if (auto err = add_restriction(seen[*ci], r.operator_, tbl.cols[*ci].name)) {
                    return err;
                }
            } else if (type_matches_tag<WhereClause::TupleExpressionRelation>(rel.value)) {
                const auto& r = get<WhereClause::TupleExpressionRelation>(rel.value);
                for (const auto& column : r.columns) {
                    Optional<U64> ci = schema::find_column(tbl, column.identifier);
                    if (!ci) {
                        return undefined(column.identifier);
                    }
                    if (tbl.cols[*ci].key_kind != schema::KeyKind::ClusteringKey) {
                        return AutoString8("Multi-column relations can only be applied to clustering columns but was applied to: ") + AutoString8(tbl.cols[*ci].name);
                    }
                }
                if (r.columns.length > 0) {
                    U64 first = *schema::find_column(tbl, r.columns[0].identifier);
                    if (auto err = add_restriction(seen[first], r.operator_, tbl.cols[first].name)) {
                        return err;
                    }
                }
            }
        }
        for (const auto& rel : where.relations) {
            if (!type_matches_tag<WhereClause::TupleExpressionRelation>(rel.value)) {
                continue;
            }
            const auto& r = get<WhereClause::TupleExpressionRelation>(rel.value);
            if (r.columns.length == 0 || r.operator_ == Operator::eq || r.operator_ == Operator::in) {
                continue;
            }
            U64 position = *find_ck_position(tbl, r.columns[0].identifier);
            for (U64 i = 0; i < position; i++) {
                if (!seen[tbl.clustering_key_col_indices[i]].equality) {
                    return AutoString8("Multi-column slice restrictions cannot be used for filtering.");
                }
            }
        }
        return {};
    }

    // A relation Cassandra rejects whatever the data: a primary-key value the key column's type
    // cannot hold, multi-column relations out of key order, or IN on a non-frozen collection.
    // Whether WHERE has CONTAINS or CONTAINS KEY on a clustering column, which an unindexed
    // query answers only by filtering.
    static bool clustering_element_restriction(const WhereClause& where, const schema::Table& tbl) {
        for (const auto& rel : where.relations) {
            if (!type_matches_tag<WhereClause::ColumnExpressionRelation>(rel.value)) {
                continue;
            }
            const auto&   r  = get<WhereClause::ColumnExpressionRelation>(rel.value);
            Optional<U64> ci = schema::find_column(tbl, r.column.identifier);
            if (ci && tbl.cols[*ci].key_kind == schema::KeyKind::ClusteringKey && (r.operator_ == Operator::contains || r.operator_ == Operator::contains_key)) {
                return true;
            }
        }
        return false;
    }

    // token(...) in WHERE names every partition key column, in order.
    static Optional<AutoString8> token_relation_error(const WhereClause::TokenRelation& r, const schema::Table& tbl) {
        bool in_order = r.columns.length == tbl.partition_key_col_indices.length;
        for (U64 i = 0; i < r.columns.length; i++) {
            Optional<U64> ci = schema::find_column(tbl, r.columns[i].identifier);
            if (!ci) {
                return AutoString8("Undefined column name ") + r.columns[i].identifier;
            }
            if (tbl.cols[*ci].key_kind != schema::KeyKind::PartitionKey) {
                return AutoString8("The token() function is only supported on the partition key, found on ") + r.columns[i].identifier;
            }
            in_order = in_order && tbl.partition_key_col_indices[i] == *ci;
        }
        if (in_order) {
            return {};
        }
        AutoString8 names{""};
        for (U64 i = 0; i < tbl.partition_key_col_indices.length; i++) {
            names = names + (i > 0 ? ", " : "") + tbl.cols[tbl.partition_key_col_indices[i]].name;
        }
        return r.columns.length == tbl.partition_key_col_indices.length ? AutoString8("The token function arguments must be in the partition key order: ") + names
                                                                        : AutoString8("The token() function must be applied to all partition key components or none of them");
    }

    static Optional<AutoString8> where_relation_error(const WhereClause& where, const schema::Table& tbl, const EvalContext& ctx) {
        if (auto err = where_restriction_error(where, tbl)) {
            return err;
        }
        for (const auto& rel : where.relations) {
            if (type_matches_tag<WhereClause::TokenRelation>(rel.value)) {
                if (auto err = token_relation_error(get<WhereClause::TokenRelation>(rel.value), tbl)) {
                    return err;
                }
                continue;
            }
            if (type_matches_tag<WhereClause::TupleExpressionRelation>(rel.value) && !tuple_columns_in_key_order(get<WhereClause::TupleExpressionRelation>(rel.value), tbl)) {
                return AutoString8("Clustering columns must appear in the PRIMARY KEY order in multi-column relations");
            }
            if (type_matches_tag<WhereClause::SubscriptedRelation>(rel.value)) {
                const auto&   r  = get<WhereClause::SubscriptedRelation>(rel.value);
                Optional<U64> ci = schema::find_column(tbl, r.column.identifier);
                if (ci && type_matches_tag<type::Map>(tbl.cols[*ci].type.value) && get<type::Map>(tbl.cols[*ci].type.value).frozen) {
                    return AutoString8("Map-entry equality predicates on frozen map column ") + tbl.cols[*ci].name + " are not supported";
                }
                if (ci && type_matches_tag<type::Map>(tbl.cols[*ci].type.value)) {
                    const auto& m        = get<type::Map>(tbl.cols[*ci].type.value);
                    AutoString8 key_of   = AutoString8("key(") + tbl.cols[*ci].name + ")";
                    AutoString8 value_of = AutoString8("value(") + tbl.cols[*ci].name + ")";
                    if (auto err = value_type_error(evaluate(r.subscript, ctx), key_of, m.key, ctx)) {
                        return err;
                    }
                    if (auto err = value_type_error(evaluate(r.value, ctx), value_of, m.value, ctx)) {
                        return err;
                    }
                }
                continue;
            }
            if (!type_matches_tag<WhereClause::ColumnExpressionRelation>(rel.value)) {
                continue;
            }
            const auto&   r                = get<WhereClause::ColumnExpressionRelation>(rel.value);
            Optional<U64> ci               = schema::find_column(tbl, r.column.identifier);
            bool          element_operator = r.operator_ == Operator::contains || r.operator_ == Operator::contains_key;
            if (ci && r.operator_ == Operator::is_not) {
                return AutoString8(tbl.cols[*ci].name) + " IS NOT NULL is only supported in materialized view creation";
            }
            if (ci && r.operator_ == Operator::like) {
                return AutoString8("LIKE restriction is only supported on properly indexed columns. ") + tbl.cols[*ci].name + " LIKE ? is not valid.";
            }
            if (ci && r.operator_ == Operator::contains_key && !type_matches_tag<type::Map>(tbl.cols[*ci].type.value)) {
                return AutoString8("Cannot use CONTAINS KEY on non-map column ") + tbl.cols[*ci].name;
            }
            if (ci && r.operator_ == Operator::contains && !col_is_collection(tbl.cols[*ci]) && !type_matches_tag<type::Vector>(tbl.cols[*ci].type.value)) {
                return AutoString8("Cannot use CONTAINS on non-collection column ") + tbl.cols[*ci].name;
            }
            if (ci && !element_operator && col_is_collection(tbl.cols[*ci]) && !is_frozen_collection(tbl.cols[*ci].type)) {
                return AutoString8("Collection column '") + AutoString8(tbl.cols[*ci].name) + AutoString8("' (") + to_str(tbl.cols[*ci].type) + AutoString8(") cannot be restricted by a '") + AutoString8(relation_operator_text(r.operator_)) + AutoString8("' relation");
            }
            if (!ci || tbl.cols[*ci].key_kind == schema::KeyKind::None || r.operator_ == Operator::contains || r.operator_ == Operator::contains_key) {
                continue;
            }
            Evaluated eval = evaluate(r.value, ctx);
            if (r.operator_ != Operator::in) {
                if (auto err = key_value_type_error(eval, tbl.cols[*ci], ctx)) {
                    return err;
                }
                continue;
            }
            const DynamicArray<Term>* elements = type_matches_tag<TupleLiteral>(eval.value)        ? &get<TupleLiteral>(eval.value).elements
                                               : type_matches_tag<ListOrVectorLiteral>(eval.value) ? &get<ListOrVectorLiteral>(eval.value).elements
                                                                                                   : nullptr;
            for (U64 i = 0; elements != nullptr && i < elements->length; i++) {
                if (auto err = key_value_type_error(evaluate((*elements)[i], ctx), tbl.cols[*ci], ctx)) {
                    return err;
                }
            }
        }
        return {};
    }

    static bool is_slice_operator(Operator op) {
        return op == Operator::lt || op == Operator::le || op == Operator::gt || op == Operator::ge;
    }

    static bool type_contains_duration(const type::Type& t) {
        return visit(t.value, [](const auto& v) -> bool {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, type::Basic>) {
                return v == type::Basic::duration;
            } else if constexpr (SameAs<T, type::List> || SameAs<T, type::Vector>) {
                return type_contains_duration(v.element);
            } else if constexpr (SameAs<T, type::Set>) {
                return type_contains_duration(v.key);
            } else if constexpr (SameAs<T, type::Map>) {
                return type_contains_duration(v.key) || type_contains_duration(v.value);
            } else if constexpr (SameAs<T, type::Tuple>) {
                for (const auto& e : v.elements) {
                    if (type_contains_duration(e)) {
                        return true;
                    }
                }
                return false;
            } else {
                for (const auto& f : v.udt->field_types) {
                    if (type_contains_duration(f)) {
                        return true;
                    }
                }
                return false;
            }
        });
    }

    static bool where_has_slice_on_duration(const WhereClause& where, const schema::Table& tbl) {
        for (const auto& rel : where.relations) {
            if (!type_matches_tag<WhereClause::ColumnExpressionRelation>(rel.value)) {
                continue;
            }
            const auto& r = get<WhereClause::ColumnExpressionRelation>(rel.value);
            if (!is_slice_operator(r.operator_)) {
                continue;
            }
            String8 cname(r.column.identifier.c_str, r.column.identifier.length);
            for (const auto& col : tbl.cols) {
                // @note durations are unordered, including inside collections, tuples and UDTs
                if (!col.dropped && col.name == cname && type_contains_duration(col.type)) {
                    return true;
                }
            }
        }
        return false;
    }

    // Apply a single-column range bound to `bounds`. When `direction == DESC`,
    // logical </> map onto byte >/< since DESC values are encoded byte-inverted,
    // so the begin/end roles swap. `partial` marks bounds that cover a prefix
    // shorter than the full composite key (forces prefix-aware comparison).
    static void apply_range_bound(KeyBounds& bounds, Operator op, Sort direction, DynamicArray<U8> bytes, bool partial) {
        if (direction == Sort::DESC) {
            switch (op) {
                case Operator::lt:
                    op = Operator::gt;
                    break;
                case Operator::le:
                    op = Operator::ge;
                    break;
                case Operator::gt:
                    op = Operator::lt;
                    break;
                case Operator::ge:
                    op = Operator::le;
                    break;
                default:
                    break;
            }
        }
        switch (op) {
            case Operator::lt:
                bounds.end            = move(bytes);
                bounds.has_end        = true;
                bounds.end_inclusive  = false;
                bounds.end_is_partial = partial;
                break;
            case Operator::le:
                bounds.end            = move(bytes);
                bounds.has_end        = true;
                bounds.end_inclusive  = true;
                bounds.end_is_partial = partial;
                break;
            case Operator::gt:
                bounds.begin            = move(bytes);
                bounds.has_begin        = true;
                bounds.begin_inclusive  = false;
                bounds.begin_is_partial = partial;
                break;
            case Operator::ge:
                bounds.begin            = move(bytes);
                bounds.has_begin        = true;
                bounds.begin_inclusive  = true;
                bounds.begin_is_partial = partial;
                break;
            default:
                break;
        }
    }

    // @note Equality values are collected per position so compound keys are only
    // serialized when all positions are filled; partial matches fall to filter.
    // in_seen[i]=true even when the IN list is empty so we can detect zero-row queries.
    struct KeyConstraints {
        DynamicArray<Optional<Evaluated>>     eq_vals;
        DynamicArray<WhereClause::Relation>   eq_rels;
        DynamicArray<DynamicArray<Evaluated>> in_vals;
        DynamicArray<bool>                    in_seen;
        // @note set when this position carries a non-EQ inequality restriction
        // (>, <, >=, <=). Unused for partition keys.
        DynamicArray<bool> range_seen;
        // @note set when the IN restriction was written as `col IN ?` — the whole list bound
        // to a single marker, whose element count isn't known until execute binds it. Even
        // though this re-plan-per-execute engine evaluates bind markers eagerly (so in_vals[i]
        // may end up length 1 at plan time), Cassandra's "single-value IN counts as equality"
        // allowance is a property of the CQL *text* (`IN (?)`/`IN (1)`, a syntactically
        // one-element list) — not of how many values happen to be bound. Distinguishing this
        // keeps that promotion from firing for `IN ?` bound to a one-element list.
        DynamicArray<bool> in_from_bind_marker;
    };

    static void init_constraints(KeyConstraints& kc, U64 n) {
        resize(kc.eq_vals, n);
        resize(kc.in_vals, n);
        resize(kc.in_seen, n);
        resize(kc.range_seen, n);
        resize(kc.in_from_bind_marker, n);
        for (U64 i = 0; i < n; i++) {
            kc.in_seen[i]             = false;
            kc.range_seen[i]          = false;
            kc.in_from_bind_marker[i] = false;
        }
    }

    static bool all_positions_eq(const KeyConstraints& kc, U64 n) {
        if (n == 0) {
            return false;
        }
        for (U64 i = 0; i < n; i++) {
            if (!kc.eq_vals[i]) {
                return false;
            }
        }
        return true;
    }

    static bool all_positions_covered(const KeyConstraints& kc, U64 n) {
        for (U64 i = 0; i < n; i++) {
            if (!kc.eq_vals[i] && !kc.in_seen[i]) {
                return false;
            }
        }
        return true;
    }

    static bool any_empty_in(const KeyConstraints& kc, U64 n) {
        for (U64 i = 0; i < n; i++) {
            if (kc.in_seen[i] && kc.in_vals[i].length == 0) {
                return true;
            }
        }
        return false;
    }

    static DynamicArray<Evaluated> drain_eq_combo(KeyConstraints& kc, U64 n) {
        DynamicArray<Evaluated> out;
        for (U64 i = 0; i < n; i++) {
            push_back(out, move(*kc.eq_vals[i]));
        }
        return out;
    }

    static bool same_bytes(const DynamicArray<U8>& a, const DynamicArray<U8>& b) {
        return a.length == b.length && (a.length == 0 || os::memory_compare(a.ptr, b.ptr, a.length) == 0);
    }

    template<typename Serialize, typename T>
    static void build_cartesian_combos(const KeyConstraints& kc, U64 n, Serialize&& serialize, DynamicArray<T>& out) {
        DynamicArray<U64> sizes;
        resize(sizes, n);
        U64 total = 1;
        for (U64 i = 0; i < n; i++) {
            sizes[i] = kc.eq_vals[i] ? 1 : kc.in_vals[i].length;
            total *= sizes[i];
        }
        for (U64 idx = 0; idx < total; idx++) {
            DynamicArray<Evaluated> combo;
            U64                     stride = total;
            for (U64 i = 0; i < n; i++) {
                stride /= sizes[i];
                U64 choice = (idx / stride) % sizes[i];
                push_back(combo, kc.eq_vals[i] ? *kc.eq_vals[i] : kc.in_vals[i][choice]);
            }
            auto key  = serialize(combo);
            bool seen = false;
            for (const auto& existing : out) {
                seen |= same_bytes(existing, key);
            }
            if (!seen) {
                push_back(out, move(key));
            }
        }
    }

    // Orders the partitions of a partition key IN by their key values, as Cassandra returns them,
    // rather than by token or by the order of the IN list.
    static void sort_partition_keys(const schema::Table& tbl, DynamicArray<DynamicArray<U8>>& keys) {
        sort::sort<DynamicArray<U8>, U64>(keys, [&tbl](const DynamicArray<U8>& a, const DynamicArray<U8>& b) {
            DynamicArray<ColumnValue> av = key::decode_partition_key(tbl, TArrayView<const U8, U16>(a.ptr, U16(a.length)));
            DynamicArray<ColumnValue> bv = key::decode_partition_key(tbl, TArrayView<const U8, U16>(b.ptr, U16(b.length)));
            for (U64 i = 0; i < av.length && i < bv.length; i++) {
                if (S32 c = compare_typed_values(av[i], bv[i], tbl.cols[tbl.partition_key_col_indices[i]].type); c != 0) {
                    return c < 0;
                }
            }
            return false;
        });
    }

    // @note matches the kind a collection-index lookup needs for `col CONTAINS x`
    // (Values for list/set/map) or `col CONTAINS KEY x` (Keys for map). Returns
    // false when no compatible index exists or the operator is wrong for the column.
    static bool try_capture_collection_index(RowLocator& locator, const schema::Table& tbl, U64 ci, Operator op, const Evaluated& eval) {
        if (locator.index_col_idx) {
            return false;
        }
        const auto&                 col_type  = tbl.cols[ci].type;
        schema::IndexKind           want_kind = schema::IndexKind::Values;
        Optional<const type::Type*> element;
        visit(col_type.value, [&](const auto& v) {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, type::List> || SameAs<T, type::Vector>) {
                if (op == Operator::contains) {
                    element = &v.element;
                }
            } else if constexpr (SameAs<T, type::Set>) {
                if (op == Operator::contains) {
                    element = &v.key;
                }
            } else if constexpr (SameAs<T, type::Map>) {
                if (op == Operator::contains) {
                    element = &v.value;
                } else if (op == Operator::contains_key) {
                    want_kind = schema::IndexKind::Keys;
                    element   = &v.key;
                }
            }
        });
        if (!element) {
            return false;
        }
        const schema::Index* matched = nullptr;
        for (const auto& idx : tbl.indexes) {
            if (idx.col_idx == ci && idx.kind == want_kind) {
                matched = &idx;
                break;
            }
        }
        if (matched == nullptr) {
            return false;
        }
        locator.index_col_idx    = ci;
        locator.index_kind       = want_kind;
        locator.index_key_prefix = key::encode_index_prefix(eval, **element);
        return true;
    }

    static U64 longest_bound(const KeyBounds& b) {
        U64 longest = max(b.begin.length, b.end.length);
        for (const auto& v : b.in_values) {
            longest = max(longest, v.length);
        }
        return longest;
    }

    // @note stored keys are addressed with 16-bit lengths, so a longer lookup key cannot be searched
    static Optional<AutoString8> oversized_lookup_error(const RowLocator& locator, const schema::Table& tbl) {
        constexpr U64 limit      = io::MAX_CQL_KEY_VALUE_BYTES;
        bool          ck_indexed = false;
        for (const schema::Index& idx : tbl.indexes) {
            ck_indexed = ck_indexed || tbl.cols[idx.col_idx].key_kind == schema::KeyKind::ClusteringKey;
        }
        U64 pk_length = longest_bound(locator.pk);
        U64 ck_length = longest_bound(locator.ck);
        if (locator.index_key_prefix.length > limit || (ck_length > limit && ck_indexed)) {
            return AutoString8("Index expression values may not be larger than 64K");
        }
        if (max(pk_length, ck_length) > limit) {
            return AutoString8("Key length of ") + plexdb::to_str(S64(max(pk_length, ck_length))) + " is longer than maximum of " + plexdb::to_str(S64(limit));
        }
        return {};
    }

    Pair<RowLocator, FilterPlan> build_row_locator(const WhereClause& where, const schema::Table& tbl, const EvalContext& ctx) {
        RowLocator locator{};
        FilterPlan filter{};

        U64 n_pk = tbl.partition_key_col_indices.length;
        U64 n_ck = tbl.clustering_key_col_indices.length;

        auto col_is_indexed = [&](U64 ci) -> bool {
            for (const auto& idx : tbl.indexes) {
                if (idx.col_idx == ci && schema::indexes_whole_value(tbl.cols[ci].type, idx.kind)) {
                    return true;
                }
            }
            return false;
        };
        auto try_capture_index = [&](U64 ci, const Evaluated& eval) {
            if (locator.index_col_idx) {
                return;
            }
            // an empty value is not indexed, so its lookup scans
            if (is_null_eval(eval) || (type_matches_tag<ColumnValue>(eval.value) && type_matches_tag<Empty>(get<ColumnValue>(eval.value)))) {
                return;
            }
            if (!col_is_indexed(ci)) {
                return;
            }
            for (const auto& idx : tbl.indexes) {
                if (idx.col_idx == ci && schema::indexes_whole_value(tbl.cols[ci].type, idx.kind)) {
                    locator.index_kind = idx.kind;
                }
            }
            locator.index_col_idx    = ci;
            locator.index_key_prefix = key::encode_index_prefix(eval, tbl.cols[ci].type);
        };

        // One index answers a query that spans partitions; restrictions on other indexed columns
        // then filter.
        bool second_index_restriction = false;

        KeyConstraints pk;
        KeyConstraints ck;
        init_constraints(pk, n_pk);
        init_constraints(ck, n_ck);

        // Multi-column tuple IN: each outer entry is one combination, inner Optional<Evaluated>
        // indexed by CK position (empty if that CK not specified by the tuple).
        DynamicArray<DynamicArray<Optional<Evaluated>>> ck_tuple_in_combos;

        for (const auto& rel : where.relations) {
            visit(rel.value, [&](const auto& r) {
                using T = RemoveCVRef<decltype(r)>;
                if constexpr (SameAs<T, WhereClause::ColumnExpressionRelation>) {
                    auto pk_pos = find_pk_position(tbl, r.column.identifier);
                    auto ck_pos = find_ck_position(tbl, r.column.identifier);

                    if (static_cast<bool>(pk_pos)) {
                        Evaluated eval = evaluate(r.value, ctx);
                        if (r.operator_ == Operator::eq) {
                            if (!is_null_eval(eval) && io::evaluated_exceeds_max_key_size(eval)) {
                                // @note reported through chain_violation: this layer has no PlanResult
                                filter.chain_violation         = PlanError::TypeMismatch;
                                filter.chain_violation_message = AutoString8("Key value too large");
                            } else if (!is_null_eval(eval)) {
                                pk.eq_vals[*pk_pos] = eval;
                                push_back(pk.eq_rels, rel);
                                try_capture_index(tbl.partition_key_col_indices[*pk_pos], eval);
                            }
                        } else if (r.operator_ == Operator::in) {
                            // Collect IN values per PK position for multi-partition mutations.
                            // IN (a, b) parses as TupleLiteral; IN [a, b] parses as ListOrVectorLiteral.
                            pk.in_seen[*pk_pos] = true;
                            visit(eval.value, [&](const auto& lv) {
                                using LT = RemoveCVRef<decltype(lv)>;
                                if constexpr (SameAs<LT, ListOrVectorLiteral> || SameAs<LT, TupleLiteral>) {
                                    for (const Term& elem : lv.elements) {
                                        Evaluated ev = evaluate(elem, ctx);
                                        if (!is_null_eval(ev)) {
                                            push_back(pk.in_vals[*pk_pos], ev);
                                        }
                                    }
                                }
                            });
                            // Also add as filter predicate for SELECT (no ALLOW FILTERING needed for PK IN).
                            push_back(filter.predicates, rel);
                        } else {
                            push_back(filter.predicates, rel);
                            filter.needs_allow_filtering = true;
                        }
                    } else if (static_cast<bool>(ck_pos) && n_ck > 0) {
                        Evaluated eval = evaluate(r.value, ctx);
                        if (r.operator_ == Operator::eq) {
                            if (!is_null_eval(eval)) {
                                ck.eq_vals[*ck_pos] = eval;
                                push_back(ck.eq_rels, rel);
                                try_capture_index(tbl.clustering_key_col_indices[*ck_pos], eval);
                            }
                        } else if (r.operator_ == Operator::in) {
                            ck.in_seen[*ck_pos] = true;
                            // @note bind_values_to_statement substitutes bind markers into the
                            // AST before planning runs, so `r.value` is never a bare BindMarker
                            // here even for `col IN ?` — it's already replaced with the bound
                            // Term. A whole-list bind (`IN ?`) substitutes to a ListOrVectorLiteral
                            // (matching the list<T> bind-variable type); a parenthesized IN-list
                            // (`IN (1, 2)`, or `IN (?)` after its one element is bound) is always
                            // a TupleLiteral (parser.cpp's in_value_list). Only the latter shape
                            // is known-cardinality at the CQL-text level, so only it may promote
                            // a single value to the equality prefix below.
                            ck.in_from_bind_marker[*ck_pos] = !type_matches_tag<TupleLiteral>(r.value.value);
                            visit(eval.value, [&](const auto& lv) {
                                using LT = RemoveCVRef<decltype(lv)>;
                                if constexpr (SameAs<LT, ListOrVectorLiteral> || SameAs<LT, TupleLiteral>) {
                                    for (const Term& elem : lv.elements) {
                                        Evaluated ev = evaluate(elem, ctx);
                                        if (!is_null_eval(ev)) {
                                            push_back(ck.in_vals[*ck_pos], ev);
                                        }
                                    }
                                }
                            });
                            push_back(filter.predicates, rel);
                        } else if (r.operator_ == Operator::contains || r.operator_ == Operator::contains_key) {
                            push_back(filter.predicates, rel);
                            filter.needs_allow_filtering = true;
                        } else if (*ck_pos == 0) {
                            Sort dir = tbl.cols[tbl.clustering_key_col_indices[0]].clustering_order;
                            apply_range_bound(locator.ck, r.operator_, dir, key::encode_clustering_single(tbl, eval), n_ck > 1);
                            ck.range_seen[0] = true;
                            // @note CK range also goes to filter for post-scan evaluation;
                            // does not set needs_allow_filtering — CK filtering is efficient.
                            push_back(filter.predicates, rel);
                        } else {
                            // Range on a non-leading CK position; the locator can't honor it,
                            // so it falls to filter. Tracked in range_seen so the chain
                            // validator can detect "preceding column restricted by non-EQ".
                            ck.range_seen[*ck_pos] = true;
                            push_back(filter.predicates, rel);
                        }
                    } else {
                        bool covered_by_index = false;
                        if (r.operator_ == Operator::eq) {
                            if (Optional<U64> ci_opt = schema::find_column(tbl, r.column.identifier); ci_opt && col_is_indexed(*ci_opt)) {
                                Evaluated eval = evaluate(r.value, ctx);
                                if (!is_null_eval(eval)) {
                                    second_index_restriction = second_index_restriction || (locator.index_col_idx && *locator.index_col_idx != *ci_opt);
                                    try_capture_index(*ci_opt, eval);
                                    covered_by_index = true;
                                }
                            }
                        } else if (r.operator_ == Operator::contains || r.operator_ == Operator::contains_key) {
                            if (Optional<U64> ci_opt = schema::find_column(tbl, r.column.identifier); ci_opt) {
                                Evaluated eval = evaluate(r.value, ctx);
                                if (!is_null_eval(eval)) {
                                    covered_by_index = try_capture_collection_index(
                                        locator, tbl, *ci_opt, r.operator_, eval
                                    );
                                }
                            }
                        }
                        push_back(filter.predicates, rel);
                        if (!covered_by_index) {
                            filter.needs_allow_filtering = true;
                        }
                    }
                } else if constexpr (SameAs<T, WhereClause::TupleExpressionRelation>) {
                    if (r.operator_ == Operator::in && r.columns.length > 0) {
                        // (ck1 [, ck2]) IN ((v0a [, v0b]), (v1a [, v1b]))
                        // Only generate ck.in_vals when every column in the tuple is a CK.
                        bool all_ck_in = true;
                        for (U64 i = 0; i < r.columns.length && all_ck_in; i++) {
                            all_ck_in = static_cast<bool>(find_ck_position(tbl, r.columns[i].identifier));
                        }
                        if (all_ck_in && r.columns.length > 1 && r.values.length == 1 && !r.values_bound_as_list) {
                            // A single-value multi-column tuple IN is equality:
                            // (b, c) IN ((1, 2)) === b = 1 AND c = 2. Feeding this through
                            // in_seen/ck_tuple_in_combos like a real IN would leave ck.eq_vals
                            // unset, which ORDER BY validation and the equality-prefix chain
                            // check (both keyed on ck.eq_vals) don't recognize as a fixed prefix.
                            visit(r.values[0].value, [&](const auto& v) {
                                using VT = RemoveCVRef<decltype(v)>;
                                if constexpr (SameAs<VT, TupleLiteral>) {
                                    for (U64 i = 0; i < v.elements.length && i < r.columns.length; i++) {
                                        auto ck_pos = find_ck_position(tbl, r.columns[i].identifier);
                                        if (ck_pos) {
                                            ck.eq_vals[*ck_pos] = evaluate(v.elements[i], ctx);
                                        }
                                    }
                                }
                            });
                        } else if (all_ck_in) {
                            for (U64 ci = 0; ci < r.columns.length; ci++) {
                                auto ck_pos = find_ck_position(tbl, r.columns[ci].identifier);
                                if (ck_pos) {
                                    ck.in_seen[*ck_pos] = true;
                                }
                            }
                            if (r.columns.length > 1) {
                                // Multi-column: each value-tuple is a pre-paired combination.
                                for (const Term& val_term : r.values) {
                                    DynamicArray<Optional<Evaluated>> combo;
                                    resize(combo, n_ck);
                                    visit(val_term.value, [&](const auto& v) {
                                        using VT = RemoveCVRef<decltype(v)>;
                                        if constexpr (SameAs<VT, TupleLiteral>) {
                                            for (U64 i = 0; i < v.elements.length && i < r.columns.length; i++) {
                                                auto ck_pos = find_ck_position(tbl, r.columns[i].identifier);
                                                if (ck_pos) {
                                                    combo[*ck_pos] = evaluate(v.elements[i], ctx);
                                                }
                                            }
                                        }
                                    });
                                    push_back(ck_tuple_in_combos, move(combo));
                                }
                            } else {
                                // Single-column: feed ck.in_vals for cartesian product.
                                for (const Term& val_term : r.values) {
                                    visit(val_term.value, [&](const auto& v) {
                                        using VT = RemoveCVRef<decltype(v)>;
                                        if constexpr (SameAs<VT, TupleLiteral>) {
                                            auto ck_pos = find_ck_position(tbl, r.columns[0].identifier);
                                            if (ck_pos && v.elements.length > 0) {
                                                push_back(ck.in_vals[*ck_pos], evaluate(v.elements[0], ctx));
                                            }
                                        } else {
                                            auto ck_pos = find_ck_position(tbl, r.columns[0].identifier);
                                            if (ck_pos) {
                                                push_back(ck.in_vals[*ck_pos], evaluate(val_term, ctx));
                                            }
                                        }
                                    });
                                }
                            }
                        }
                        push_back(filter.predicates, rel);
                    } else if (r.operator_ == Operator::eq && tuple_rhs_is_compatible(r)) {
                        // Determine whether all named columns belong to the PK or CK.
                        bool all_pk = (r.columns.length <= n_pk);
                        for (U64 i = 0; i < r.columns.length && all_pk; i++) {
                            all_pk = static_cast<bool>(find_pk_position(tbl, r.columns[i].identifier));
                        }
                        bool all_ck = !all_pk && (r.columns.length <= n_ck);
                        for (U64 i = 0; i < r.columns.length && all_ck; i++) {
                            all_ck = static_cast<bool>(find_ck_position(tbl, r.columns[i].identifier));
                        }

                        if (all_pk) {
                            for (U64 i = 0; i < r.columns.length; i++) {
                                auto pk_pos         = find_pk_position(tbl, r.columns[i].identifier);
                                pk.eq_vals[*pk_pos] = evaluate(tuple_value_at(r, i), ctx);
                            }
                            push_back(pk.eq_rels, rel);
                        } else if (all_ck) {
                            for (U64 i = 0; i < r.columns.length; i++) {
                                auto ck_pos         = find_ck_position(tbl, r.columns[i].identifier);
                                ck.eq_vals[*ck_pos] = evaluate(tuple_value_at(r, i), ctx);
                            }
                            push_back(ck.eq_rels, rel);
                        } else {
                            push_back(filter.predicates, rel);
                            filter.needs_allow_filtering = true;
                        }
                    } else {
                        if (r.columns.length == 1 && r.values.length == 1 && n_ck > 0) {
                            auto ck_pos = find_ck_position(tbl, r.columns[0].identifier);
                            if (ck_pos && *ck_pos == 0) {
                                Evaluated eval = evaluate(r.values[0], ctx);
                                Sort      dir  = tbl.cols[tbl.clustering_key_col_indices[0]].clustering_order;
                                apply_range_bound(locator.ck, r.operator_, dir, key::encode_clustering_single(tbl, eval), n_ck > 1);
                                ck.range_seen[0] = true;
                            }
                        } else if (is_inequality(r.operator_) && r.columns.length > 1 && tuple_rhs_is_compatible(r) && n_ck > 0) {
                            // Lex compare on a parenthesized clustering-key prefix
                            // requires the LHS to be a prefix CK[0..k-1] and all referenced
                            // CK columns to share one clustering order.
                            bool prefix_ok = (r.columns.length <= n_ck);
                            for (U64 i = 0; i < r.columns.length && prefix_ok; i++) {
                                auto pos  = find_ck_position(tbl, r.columns[i].identifier);
                                prefix_ok = static_cast<bool>(pos) && *pos == i;
                            }
                            if (prefix_ok) {
                                Sort dir      = tbl.cols[tbl.clustering_key_col_indices[0]].clustering_order;
                                bool same_dir = true;
                                for (U64 i = 1; i < r.columns.length; i++) {
                                    if (tbl.cols[tbl.clustering_key_col_indices[i]].clustering_order != dir) {
                                        same_dir = false;
                                        break;
                                    }
                                }
                                if (same_dir) {
                                    DynamicArray<Evaluated> evals;
                                    for (U64 i = 0; i < r.columns.length; i++) {
                                        push_back(evals, evaluate(tuple_value_at(r, i), ctx));
                                    }
                                    auto             prefix_view = TArrayView<const Evaluated, U64>{evals.ptr, evals.length};
                                    DynamicArray<U8> bytes       = key::encode_clustering_prefix(tbl, prefix_view);
                                    bool             partial     = r.columns.length < n_ck;
                                    apply_range_bound(locator.ck, r.operator_, dir, move(bytes), partial);
                                    // @note tuple range is a single lex compare on the
                                    // CK[0..k-1] prefix; only the leading column is
                                    // "non-EQ restricted" for chain-validation purposes.
                                    ck.range_seen[0] = true;
                                }
                            }
                        }
                        push_back(filter.predicates, rel);
                    }
                } else if constexpr (SameAs<T, WhereClause::TokenRelation>) {
                    push_back(filter.predicates, rel);
                } else if constexpr (SameAs<T, WhereClause::SubscriptedRelation>) {
                    bool covered_by_index = false;
                    if (r.operator_ == Operator::eq) {
                        if (Optional<U64> ci_opt = schema::find_column(tbl, r.column.identifier); ci_opt && type_matches_tag<type::Map>(tbl.cols[*ci_opt].type.value)) {
                            U64         ci       = *ci_opt;
                            const auto& m        = get<type::Map>(tbl.cols[ci].type.value);
                            Evaluated   key_eval = evaluate(r.subscript, ctx);
                            Evaluated   val_eval = evaluate(r.value, ctx);
                            if (!is_null_eval(key_eval) && !is_null_eval(val_eval) && type_matches_tag<type::Basic>(m.key.value) && type_matches_tag<type::Basic>(m.value.value)) {
                                for (const auto& idx : tbl.indexes) {
                                    if (idx.col_idx == ci && idx.kind == schema::IndexKind::Entries && !locator.index_col_idx) {
                                        locator.index_col_idx    = ci;
                                        locator.index_kind       = schema::IndexKind::Entries;
                                        locator.index_key_prefix = key::encode_index_prefix_entries(key_eval, get<type::Basic>(m.key.value), val_eval, get<type::Basic>(m.value.value));
                                        covered_by_index         = true;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    push_back(filter.predicates, rel);
                    if (!covered_by_index) {
                        filter.needs_allow_filtering = true;
                    }
                } else {
                    static_assert(!SameAs<T, T>, "missing WHERE clause type");
                }
            });
        }

        auto serialize_pk = [&](const DynamicArray<Evaluated>& combo) {
            return key::encode_partition_key_from_evals(tbl, combo);
        };
        auto serialize_ck = [&](const DynamicArray<Evaluated>& combo) {
            return key::encode_clustering(tbl, combo);
        };

        if (all_positions_eq(pk, n_pk)) {
            DynamicArray<Evaluated> evals = drain_eq_combo(pk, n_pk);
            locator.pk.begin              = serialize_pk(evals);
            locator.pk.has_begin          = true;
            locator.pk.begin_inclusive    = true;
            locator.pk.is_equality        = true;
        } else if (all_positions_covered(pk, n_pk)) {
            locator.pk.has_in = true;
            build_cartesian_combos(pk, n_pk, serialize_pk, locator.pk.in_values);
            sort_partition_keys(tbl, locator.pk.in_values);
            for (const auto& r : pk.eq_rels) {
                push_back(filter.predicates, r);
            }
        } else if (any_empty_in(pk, n_pk)) {
            // @note empty IN list ⇒ zero-row query; has_in with empty in_values short-circuits.
            locator.pk.has_in = true;
        } else {
            for (const auto& r : pk.eq_rels) {
                push_back(filter.predicates, r);
                bool covered = false;
                if (auto rel = visit(r.value, [](const auto& v) -> const WhereClause::ColumnExpressionRelation* {
                        using T = RemoveCVRef<decltype(v)>;
                        if constexpr (SameAs<T, WhereClause::ColumnExpressionRelation>) {
                            return &v;
                        } else {
                            return nullptr;
                        }
                    })) {
                    if (Optional<U64> ci_opt = schema::find_column(tbl, rel->column.identifier); ci_opt && col_is_indexed(*ci_opt)) {
                        covered = true;
                    }
                }
                if (!covered) {
                    filter.needs_allow_filtering = true;
                }
            }
        }

        if (n_ck > 0) {
            bool ck_eq_complete = ck.eq_rels.length > 0 && all_positions_eq(ck, n_ck);
            if (ck_eq_complete) {
                DynamicArray<Evaluated> evals = drain_eq_combo(ck, n_ck);
                locator.ck.begin              = serialize_ck(evals);
                locator.ck.has_begin          = true;
                locator.ck.begin_inclusive    = true;
                locator.ck.is_equality        = true;
            } else if (all_positions_covered(ck, n_ck)) {
                locator.ck.has_in = true;
                build_cartesian_combos(ck, n_ck, serialize_ck, locator.ck.in_values);
            } else if (any_empty_in(ck, n_ck)) {
                locator.ck.has_in = true;
            }
            for (const auto& r : ck.eq_rels) {
                push_back(filter.predicates, r);
            }

            // @note each combo is a pre-paired set; positions absent from the tuple fall back to ck.eq_vals.
            for (const auto& combo : ck_tuple_in_combos) {
                bool                    all_covered = true;
                DynamicArray<Evaluated> full_combo;
                for (U64 i = 0; i < n_ck; i++) {
                    if (combo[i]) {
                        push_back(full_combo, *combo[i]);
                    } else if (ck.eq_vals[i]) {
                        push_back(full_combo, *ck.eq_vals[i]);
                    } else {
                        all_covered = false;
                        break;
                    }
                }
                if (all_covered) {
                    DynamicArray<U8> encoded = key::encode_clustering(tbl, full_combo);
                    bool             seen    = false;
                    for (const auto& existing : locator.ck.in_values) {
                        seen |= same_bytes(existing, encoded);
                    }
                    if (!seen) {
                        push_back(locator.ck.in_values, move(encoded));
                    }
                }
            }
        }

        // @note partial CK prefix EQ (c1=0 on 3-CK table) is not ck_is_equality; convert to prefix range
        if (n_ck > 1 && !locator.ck.is_equality && !locator.ck.has_begin && !locator.ck.has_end && locator.ck.in_values.length == 0 && !locator.ck.has_in) {
            U64 n_prefix = 0;
            for (U64 i = 0; i < n_ck; i++) {
                if (ck.eq_vals[i]) {
                    n_prefix++;
                } else {
                    break;
                }
            }
            if (n_prefix > 0) {
                DynamicArray<U8> prefix;
                if (n_prefix == 1) {
                    prefix = key::encode_clustering_single(tbl, *ck.eq_vals[0]);
                } else {
                    DynamicArray<Evaluated> prefix_evals;
                    for (U64 i = 0; i < n_prefix; i++) {
                        push_back(prefix_evals, *ck.eq_vals[i]);
                    }
                    prefix = key::encode_clustering_prefix(tbl, prefix_evals);
                }
                locator.ck.begin            = prefix;
                locator.ck.has_begin        = true;
                locator.ck.begin_inclusive  = true;
                locator.ck.begin_is_partial = true;
                locator.ck.end              = move(prefix);
                locator.ck.has_end          = true;
                locator.ck.end_inclusive    = true;
                locator.ck.end_is_partial   = true;
            }
        }

        // CK chain validation. The Cassandra rule is that any CK restriction at
        // position N requires a contiguous EQ/IN prefix at positions 0..N-1.
        // A non-EQ (range) at a preceding position, or no restriction at all on
        // a preceding position, are both rejected with specific wording.
        // An equality on an indexed clustering column is answered by its index, so it needs no
        // restricted prefix; the clustering equalities are then filtered after the lookup.
        bool ck_by_index = false;
        for (U64 i = 0; i < n_ck; i++) {
            ck_by_index |= static_cast<bool>(ck.eq_vals[i]) && col_is_indexed(tbl.clustering_key_col_indices[i]);
        }
        if (n_ck > 0 && !locator.ck.is_equality && !ck_by_index) {
            auto col_name = [&](U64 i) -> String8 {
                return tbl.cols[tbl.clustering_key_col_indices[i]].name;
            };
            for (U64 i = 0; i < n_ck; i++) {
                bool restricted = static_cast<bool>(ck.eq_vals[i]) || ck.in_seen[i] || ck.range_seen[i];
                if (!restricted) {
                    continue;
                }
                for (U64 j = 0; j < i; j++) {
                    bool prev_eq_or_in = static_cast<bool>(ck.eq_vals[j]) || ck.in_seen[j];
                    if (prev_eq_or_in) {
                        continue;
                    }
                    if (ck.range_seen[j]) {
                        filter.chain_violation         = PlanError::ClusteringRestrictedAfterNonEq;
                        filter.chain_violation_message = AutoString8("Clustering column \"") + AutoString8(col_name(i)) + AutoString8("\" cannot be restricted (preceding column \"") + AutoString8(col_name(j)) + AutoString8("\" is restricted by a non-EQ relation)");
                    } else {
                        filter.chain_violation         = PlanError::ClusteringRestrictedWithoutPrefix;
                        filter.chain_violation_message = AutoString8("PRIMARY KEY column \"") + AutoString8(col_name(i)) + AutoString8("\" cannot be restricted as preceding column \"") + AutoString8(col_name(j)) + AutoString8("\" is not restricted");
                    }
                    break;
                }
                if (filter.chain_violation != PlanError::None) {
                    break;
                }
            }
            // CONTAINS on a clustering column after a slice of an earlier one
            for (const auto& rel : where.relations) {
                if (filter.chain_violation != PlanError::None || !type_matches_tag<WhereClause::ColumnExpressionRelation>(rel.value)) {
                    continue;
                }
                const auto&   r      = get<WhereClause::ColumnExpressionRelation>(rel.value);
                Optional<U64> ck_pos = find_ck_position(tbl, r.column.identifier);
                if (!ck_pos || (r.operator_ != Operator::contains && r.operator_ != Operator::contains_key)) {
                    continue;
                }
                for (U64 j = 0; j < *ck_pos; j++) {
                    if (ck.range_seen[j] && !ck.eq_vals[j] && !ck.in_seen[j]) {
                        filter.chain_violation         = PlanError::ClusteringRestrictedAfterNonEq;
                        filter.chain_violation_message = AutoString8("Clustering column \"") + AutoString8(col_name(*ck_pos)) + AutoString8("\" cannot be restricted (preceding column \"") + AutoString8(col_name(j)) + AutoString8("\" is restricted by a non-EQ relation)");
                        break;
                    }
                }
            }
        }

        // @note CK EQ on position N with a smaller-N position missing is filtering inside
        // the partition; a global secondary index on N does not avoid the partition scan.
        // Only set needs_allow_filtering when there's no specific chain violation; the
        // chain validator above takes precedence.
        if (filter.chain_violation == PlanError::None) {
            bool partition_scoped = locator.pk.is_equality || locator.pk.has_in || locator.ck.has_begin || locator.ck.has_end;
            if (n_ck > 0 && !locator.ck.is_equality && partition_scoped) {
                bool prefix_broken = false;
                for (U64 i = 0; i < n_ck; i++) {
                    bool covered = static_cast<bool>(ck.eq_vals[i]) || ck.in_seen[i];
                    if (!covered) {
                        prefix_broken = true;
                    } else if (prefix_broken && static_cast<bool>(ck.eq_vals[i]) && !col_is_indexed(tbl.clustering_key_col_indices[i])) {
                        filter.needs_allow_filtering = true;
                    }
                }
            }
        }

        // A partition key restricted in part names no partition, so the scan filters.
        U64 pk_restricted = 0;
        for (U64 i = 0; i < n_pk; i++) {
            pk_restricted += static_cast<bool>(pk.eq_vals[i]) || pk.in_seen[i];
        }
        if (pk_restricted > 0 && pk_restricted < n_pk && !locator.index_col_idx) {
            filter.needs_allow_filtering = true;
        }

        // A clustering restriction across partitions filters every partition it scans, or every
        // row an index on another column finds.
        bool partition_fixed         = locator.pk.is_equality || locator.pk.has_in || locator.pk.in_values.length > 0;
        bool ck_index_used           = ck_by_index && locator.index_col_idx && tbl.cols[*locator.index_col_idx].key_kind == schema::KeyKind::ClusteringKey;
        filter.needs_allow_filtering = filter.needs_allow_filtering || (second_index_restriction && !partition_fixed);
        for (U64 i = 0; i < n_ck && !partition_fixed && !ck_index_used; i++) {
            if (static_cast<bool>(ck.eq_vals[i]) || ck.in_seen[i] || ck.range_seen[i]) {
                filter.needs_allow_filtering = true;
            }
        }

        if (ck_by_index) {
            for (const auto& rel : ck.eq_rels) {
                push_back(filter.predicates, rel);
            }
            // Clustering restrictions that are not a slice of the partition are answered by the
            // index on one column; any other is filtered.
            U64  ck_restricted = 0;
            bool ck_slice      = true;
            bool ck_gap        = false;
            for (U64 i = 0; i < n_ck; i++) {
                bool restricted = static_cast<bool>(ck.eq_vals[i]) || ck.in_seen[i] || ck.range_seen[i];
                ck_restricted += restricted;
                ck_slice = ck_slice && !(restricted && ck_gap);
                ck_gap   = ck_gap || !restricted || ck.range_seen[i];
            }
            filter.needs_allow_filtering = filter.needs_allow_filtering || (!ck_slice && ck_restricted > 1);
        }

        // @note prefer the partition lookup over the index when both are available.
        if (locator.index_col_idx && (locator.pk.is_equality || locator.pk.has_in)) {
            locator.index_col_idx    = {};
            locator.index_key_prefix = {};
        }

        // Contiguous equality-restricted CK prefix. A single-value IN counts as equality —
        // but only when the CQL text itself names exactly one value (`IN (1)`/`IN (?)`); an
        // `IN ?` bound to a one-element list looks identical once evaluated (this engine
        // re-plans on every execute with bind values already resolved) but Cassandra's
        // allowance is a property of the query text, not the bound value's cardinality.
        for (U64 i = 0; i < n_ck; i++) {
            if (static_cast<bool>(ck.eq_vals[i])) {
                locator.ck_eq_prefix_len = i + 1;
            } else if (ck.in_seen[i] && ck.in_vals[i].length == 1 && !ck.in_from_bind_marker[i]) {
                locator.ck_eq_prefix_len = i + 1;
            } else {
                break;
            }
        }

        return {move(locator), move(filter)};
    }

    // SELECT DISTINCT returns one row per partition, so it selects only partition key and static
    // columns, and every partition key column when it reads a range of partitions.
    static Optional<AutoString8> distinct_selection_error(const Select::SelectClause& select, const schema::Table& tbl, bool key_range) {
        if (select.clauses.length == 0) {
            return {};
        }
        DynamicArray<bool> selected;
        resize(selected, tbl.cols.length);
        for (const auto& clause : select.clauses) {
            if (!type_matches_tag<ColumnName>(clause.column.value)) {
                continue;
            }
            const auto&   name = get<ColumnName>(clause.column.value);
            Optional<U64> ci   = schema::find_column(tbl, name.identifier);
            if (!ci) {
                continue;
            }
            if (tbl.cols[*ci].key_kind != schema::KeyKind::PartitionKey && !tbl.cols[*ci].is_static) {
                return AutoString8("SELECT DISTINCT queries must only request partition key columns and/or static columns (not ") + AutoString8(tbl.cols[*ci].name) + AutoString8(")");
            }
            selected[*ci] = true;
        }
        for (U64 ci : tbl.partition_key_col_indices) {
            if (key_range && !selected[ci]) {
                return AutoString8("SELECT DISTINCT queries must request all the partition key columns (missing ") + AutoString8(tbl.cols[ci].name) + AutoString8(")");
            }
        }
        return {};
    }

    // ========================================================================
    // selection
    // ========================================================================
    struct SelectionLowering {
        const schema::Table& tbl;
        const EvalContext&   ctx;
        ProjectionPlan&      projection;
        PlanResult&          result;
    };

    static Optional<U32> fail_selection(SelectionLowering& l, PlanError error, AutoString8 context) {
        l.result.error   = error;
        l.result.context = move(context);
        return {};
    }

    static U32 push_node(SelectionLowering& l, SelectNode node) {
        push_back(l.projection.nodes, move(node));
        return U32(l.projection.nodes.length - 1);
    }

    static Optional<U32> lower_selector(SelectionLowering& l, const Select::Selector& sel, bool in_aggregate, AutoString8& label);

    // A term takes the type of the parameter it is passed to; elsewhere its type hint's or its
    // constant's.
    static Optional<U32> lower_term(SelectionLowering& l, const Term& term, Optional<type::Type> type, AutoString8& label) {
        Evaluated e = evaluate(term, l.ctx);
        if (!type) {
            if (Optional<type::Basic> hinted = outer_type_hint_basic(term)) {
                type = type::create_basic(*hinted);
            } else if (type_matches_tag<Literal>(e.value)) {
                if (Optional<type::Basic> preferred = functions::preferred_type(get<Literal>(e.value))) {
                    type = type::create_basic(*preferred);
                }
            }
        }
        if (!type) {
            return fail_selection(l, PlanError::Invalid, AutoString8("Cannot infer type for term in selection clause (try using a cast to force a type)"));
        }
        Optional<ColumnValue> value = io::resolve_evaluated(e, *type, l.ctx);
        if (!value) {
            return fail_selection(l, PlanError::Invalid, AutoString8("Invalid term in selection clause for type ") + to_str(*type));
        }
        label = type_matches_tag<Null>(*value) ? AutoString8("null") : to_str(*value, *type);
        return push_node(l, SelectNode{.value = SelectNode::Constant{move(*value)}, .type = move(*type)});
    }

    static Optional<U32> lower_column(SelectionLowering& l, const AutoString8& name, AutoString8& label) {
        Optional<U64> ci = schema::find_column(l.tbl, name);
        if (!ci) {
            return fail_selection(l, PlanError::ColumnNotFound, AutoString8(name));
        }
        label = AutoString8(l.tbl.cols[*ci].name);
        return push_node(l, SelectNode{.value = SelectNode::Column{*ci}, .type = l.tbl.cols[*ci].type});
    }

    static Optional<U32> lower_cell_meta(SelectionLowering& l, const Select::Function& fn, SelectNode::Meta meta, AutoString8& label) {
        bool        is_ttl      = meta == SelectNode::Meta::Ttl;
        PlanError   shape_error = is_ttl ? PlanError::InvalidTtlArgument : PlanError::InvalidWritetimeArgument;
        const char* fn_label    = is_ttl ? "ttl" : "writetime";
        if (fn.arguments.length != 1 || !type_matches_tag<ColumnName>(fn.arguments[0].value)) {
            return fail_selection(l, shape_error, AutoString8(fn_label) + AutoString8(" requires a single column argument"));
        }
        const auto&   cn = get<ColumnName>(fn.arguments[0].value);
        Optional<U64> ci = schema::find_column(l.tbl, cn.identifier);
        if (!ci) {
            return fail_selection(l, PlanError::ColumnNotFound, AutoString8(cn.identifier));
        }
        if (l.tbl.cols[*ci].key_kind != schema::KeyKind::None) {
            return fail_selection(l, shape_error, AutoString8("Cannot use selection function ") + fn_label + " on PRIMARY KEY part " + AutoString8(cn.identifier));
        }
        if (col_is_collection(l.tbl.cols[*ci])) {
            return fail_selection(l, shape_error, AutoString8("Cannot use selection function ") + fn_label + " on collection column " + AutoString8(cn.identifier));
        }
        label = AutoString8(fn_label) + "(" + AutoString8(l.tbl.cols[*ci].name) + ")";
        return push_node(l, SelectNode{
                                .value = SelectNode::CellMeta{.col_idx = *ci, .meta = meta},
                                  .type = type::create_basic(is_ttl ? type::Basic::int_ : type::Basic::bigint)
        });
    }

    // token(...) takes the partition key columns, in order.
    static Optional<U32> lower_token(SelectionLowering& l, const Select::Function& fn, AutoString8& label) {
        const U64 n_pk = l.tbl.partition_key_col_indices.length;
        if (fn.arguments.length != n_pk) {
            return fail_selection(l, PlanError::Invalid, fmt("Invalid number of arguments in call to function system.token: %llu required but %llu provided", (unsigned long long)n_pk, (unsigned long long)fn.arguments.length));
        }
        DynamicArray<U32>                 args;
        DynamicArray<functions::Argument> resolution_args;
        label = AutoString8("system.token(");
        for (U64 ai = 0; ai < n_pk; ai++) {
            if (!type_matches_tag<ColumnName>(fn.arguments[ai].value)) {
                return fail_selection(l, PlanError::Invalid, AutoString8("Invalid arguments to function 'token': arguments must be partition key column references"));
            }
            const auto&   cn = get<ColumnName>(fn.arguments[ai].value);
            U64           pk = l.tbl.partition_key_col_indices[ai];
            Optional<U64> ci = schema::find_column(l.tbl, cn.identifier);
            if (!ci) {
                return fail_selection(l, PlanError::Invalid, AutoString8("Invalid arguments to function 'token': name ") + AutoString8(cn.identifier) + " doesn't exist");
            }
            if (*ci != pk) {
                return fail_selection(l, PlanError::Invalid, AutoString8("Type error: ") + AutoString8(cn.identifier) + " cannot be passed as argument " + to_str(ai) + " of function system.token of type " + to_str(l.tbl.cols[pk].type));
            }
            AutoString8 arg_label;
            push_back(args, *lower_column(l, cn.identifier, arg_label));
            push_back(resolution_args, functions::Argument{.type = l.tbl.cols[pk].type, .literal = nullptr, .text = {}});
            label = label + (ai > 0 ? ", " : "") + arg_label;
        }
        label                        = label + ")";
        functions::Resolved resolved = functions::resolve("token", {resolution_args.ptr, resolution_args.length}, &l.tbl);
        if (!resolved.resolution) {
            return fail_selection(l, PlanError::Invalid, move(resolved.error));
        }
        return push_node(l, SelectNode{
                                .value = SelectNode::Call{.function = resolved.resolution->id, .parameters = move(resolved.resolution->parameters), .args = move(args)},
                                .type  = type::create_basic(type::Basic::bigint),
        });
    }

    static bool is_constant_count_argument(const Select::Function& fn, const EvalContext& ctx) {
        if (fn.arguments.length != 1 || !type_matches_tag<Term>(fn.arguments[0].value)) {
            return false;
        }
        Evaluated e = evaluate(get<Term>(fn.arguments[0].value), ctx);
        return type_matches_tag<Literal>(e.value) && !type_matches_tag<Null>(get<Literal>(e.value).value);
    }

    static Optional<U32> lower_function(SelectionLowering& l, const Select::Function& fn, bool in_aggregate, AutoString8& label) {
        AutoString8 name = fn.function_name;
        to_lowercase_inplace(name);
        if (name == String8("ttl") || name == String8("writetime")) {
            return lower_cell_meta(l, fn, name == String8("ttl") ? SelectNode::Meta::Ttl : SelectNode::Meta::Writetime, label);
        }
        if (name == String8("token")) {
            return lower_token(l, fn, label);
        }
        bool aggregate = functions::is_aggregate(name);
        if (aggregate && in_aggregate) {
            return fail_selection(l, PlanError::Invalid, AutoString8("aggregate functions cannot be used as arguments of aggregate functions"));
        }
        if (name == String8("count") && is_constant_count_argument(fn, l.ctx)) {
            label                     = AutoString8("count");
            l.projection.is_aggregate = true;
            return push_node(l, SelectNode{
                                    .value = SelectNode::AggregateCall{.kind = functions::Aggregate::CountRows, .slot = l.projection.aggregate_slots++, .arg = {}},
                                      .type = type::create_basic(type::Basic::bigint)
            });
        }
        if (!functions::is_known(name)) {
            const String8 similarity = "similarity_";
            bool          is_vector  = name.length >= similarity.length && String8(name.c_str, similarity.length) == similarity;
            return fail_selection(l, PlanError::Invalid, is_vector ? AutoString8(UNSUPPORTED_VECTOR_SEARCH) : AutoString8("Unknown function ") + AutoString8(fn.function_name));
        }
        AutoString8 lowered = AutoString8(name);
        to_lowercase_inplace(lowered);
        if (lowered == String8("fromjson") || lowered == String8("system.fromjson")) {
            return fail_selection(l, PlanError::Invalid, AutoString8("fromJson() cannot be used in the selection clause of a SELECT statement"));
        }

        U64                               n = fn.arguments.length;
        DynamicArray<Optional<U32>>       nodes;
        DynamicArray<AutoString8>         labels;
        DynamicArray<Evaluated>           constants;
        DynamicArray<functions::Argument> args;
        resize(nodes, n);
        resize(labels, n);
        reserve(constants, n);
        for (U64 i = 0; i < n; i++) {
            const Select::Selector& arg = fn.arguments[i];
            if (type_matches_tag<Term>(arg.value)) {
                const Term& term = get<Term>(arg.value);
                push_back(constants, evaluate(term, l.ctx));
                const Evaluated&      e      = constants[constants.length - 1];
                Optional<type::Basic> hinted = outer_type_hint_basic(term);
                push_back(args, functions::Argument{
                                    .type    = hinted ? Optional<type::Type>{type::create_basic(*hinted)} : Optional<type::Type>{},
                                    .literal = type_matches_tag<Literal>(e.value) ? &get<Literal>(e.value) : nullptr,
                                    .text    = {},
                                });
                continue;
            }
            nodes[i] = lower_selector(l, arg, in_aggregate || aggregate, labels[i]);
            if (!nodes[i]) {
                return {};
            }
            push_back(args, functions::Argument{.type = l.projection.nodes[*nodes[i]].type, .literal = nullptr, .text = labels[i]});
        }
        functions::Resolved resolved = functions::resolve(name, {args.ptr, args.length}, &l.tbl);
        if (!resolved.resolution) {
            return fail_selection(l, PlanError::Invalid, move(resolved.error));
        }
        functions::Resolution& r = *resolved.resolution;
        for (U64 i = 0; i < n; i++) {
            if (!nodes[i]) {
                nodes[i] = lower_term(l, get<Term>(fn.arguments[i].value), r.parameters[i], labels[i]);
                if (!nodes[i]) {
                    return {};
                }
            }
        }
        label = AutoString8("system.") + r.name + "(";
        for (U64 i = 0; i < n; i++) {
            label = label + (i > 0 ? ", " : "") + labels[i];
        }
        label = label + ")";
        if (r.aggregate != functions::Aggregate::None) {
            l.projection.is_aggregate = true;
            return push_node(l, SelectNode{
                                    .value = SelectNode::AggregateCall{.kind = r.aggregate, .slot = l.projection.aggregate_slots++, .arg = n > 0 ? nodes[0] : Optional<U32>{}},
                                    .type  = move(r.return_type),
            });
        }
        DynamicArray<U32> arg_nodes;
        for (const auto& node : nodes) {
            push_back(arg_nodes, *node);
        }
        return push_node(l, SelectNode{
                                .value = SelectNode::Call{.function = r.id, .parameters = move(r.parameters), .args = move(arg_nodes)},
                                .type  = move(r.return_type),
        });
    }

    static Optional<U32> lower_cast(SelectionLowering& l, const Select::Cast& cast, bool in_aggregate, AutoString8& label) {
        AutoString8   base_label;
        Optional<U32> base = lower_selector(l, cast.column, in_aggregate, base_label);
        if (!base) {
            return {};
        }
        const type::Type& from_type = l.projection.nodes[*base].type;
        if (!type_matches_tag<type::Basic>(from_type.value) || !type_matches_tag<type::Basic>(cast.to.value)) {
            return fail_selection(l, PlanError::Invalid, base_label + " of type " + to_str(from_type) + " cannot be cast to a non-native type");
        }
        type::Basic from = get<type::Basic>(from_type.value);
        type::Basic to   = get<type::Basic>(cast.to.value);
        if (from == to) {
            label = move(base_label);
            return base;
        }
        if (!functions::can_cast(from, to)) {
            return fail_selection(l, PlanError::Invalid, base_label + " of type " + to_str(from) + " cannot be cast to " + to_str(to));
        }
        label = AutoString8("cast(") + base_label + " as " + to_str(to) + ")";
        return push_node(l, SelectNode{
                                .value = SelectNode::Cast{.base = *base, .from = from, .to = to},
                                  .type = type::create_basic(to)
        });
    }

    static Optional<U32> lower_field(SelectionLowering& l, const Select::Field& field, bool in_aggregate, AutoString8& label) {
        AutoString8   base_label;
        Optional<U32> base = lower_selector(l, field.base, in_aggregate, base_label);
        if (!base) {
            return {};
        }
        const type::Type& base_type = l.projection.nodes[*base].type;
        if (!type_matches_tag<type::UdtRef>(base_type.value)) {
            return fail_selection(l, PlanError::Invalid, AutoString8("Invalid field selection: ") + base_label + " of type " + to_str(base_type) + " is not a user type");
        }
        const type::UDT& udt = *get<type::UdtRef>(base_type.value).udt;
        for (U64 i = 0; i < udt.field_names.length; i++) {
            if (udt.field_names[i] == String8(field.field)) {
                label = base_label + "." + field.field;
                return push_node(l, SelectNode{
                                        .value = SelectNode::Field{.base = *base, .field = i},
                                          .type = udt.field_types[i]
                });
            }
        }
        return fail_selection(l, PlanError::Invalid, base_label + " of type " + to_str(base_type) + " has no field " + field.field);
    }

    static Optional<U32> lower_element(SelectionLowering& l, const Select::Element& element, bool in_aggregate, AutoString8& label) {
        AutoString8   base_label;
        Optional<U32> base = lower_selector(l, element.base, in_aggregate, base_label);
        if (!base) {
            return {};
        }
        type::Type base_type = l.projection.nodes[*base].type;
        type::Type key_type;
        type::Type value_type;
        if (type_matches_tag<type::Map>(base_type.value)) {
            key_type   = get<type::Map>(base_type.value).key;
            value_type = get<type::Map>(base_type.value).value;
        } else if (type_matches_tag<type::Set>(base_type.value)) {
            key_type   = get<type::Set>(base_type.value).key;
            value_type = key_type;
        } else if (type_matches_tag<type::List>(base_type.value)) {
            return fail_selection(l, PlanError::Invalid, AutoString8("Element selection is only allowed on sets and maps, but ") + base_label + " is a list");
        } else {
            return fail_selection(l, PlanError::Invalid, AutoString8("Invalid element selection: ") + base_label + " is of type " + to_str(base_type) + " is not a collection");
        }
        Optional<U32> from;
        Optional<U32> to;
        AutoString8   from_label;
        AutoString8   to_label;
        if (element.from && !(from = lower_term(l, *element.from, key_type, from_label))) {
            return {};
        }
        if (element.to && !(to = lower_term(l, *element.to, key_type, to_label))) {
            return {};
        }
        label = base_label + "[" + from_label + (element.slice ? AutoString8("..") + to_label : AutoString8()) + "]";
        return push_node(l, SelectNode{
                                .value = SelectNode::Element{.base = *base, .from = from, .to = to, .slice = element.slice},
                                .type  = element.slice ? base_type : value_type,
        });
    }

    static Optional<U32> lower_selector(SelectionLowering& l, const Select::Selector& sel, bool in_aggregate, AutoString8& label) {
        return visit(sel.value, [&](const auto& s) -> Optional<U32> {
            using ST = RemoveCVRef<decltype(s)>;
            if constexpr (SameAs<ST, ColumnName>) {
                return lower_column(l, s.identifier, label);
            } else if constexpr (SameAs<ST, Select::Count>) {
                if (in_aggregate) {
                    return fail_selection(l, PlanError::Invalid, AutoString8("aggregate functions cannot be used as arguments of aggregate functions"));
                }
                label                     = AutoString8("count");
                l.projection.is_aggregate = true;
                return push_node(l, SelectNode{
                                        .value = SelectNode::AggregateCall{.kind = functions::Aggregate::CountRows, .slot = l.projection.aggregate_slots++, .arg = {}},
                                          .type = type::create_basic(type::Basic::bigint)
                });
            } else if constexpr (SameAs<ST, Select::Function>) {
                return lower_function(l, s, in_aggregate, label);
            } else if constexpr (SameAs<ST, Term>) {
                return lower_term(l, s, {}, label);
            } else if constexpr (SameAs<ST, Select::Cast>) {
                return lower_cast(l, s, in_aggregate, label);
            } else if constexpr (SameAs<ST, Select::Field>) {
                return lower_field(l, s, in_aggregate, label);
            } else if constexpr (SameAs<ST, Select::Element>) {
                return lower_element(l, s, in_aggregate, label);
            } else {
                static_assert(!SameAs<ST, ST>, "missing Select::Selector variant");
                return {};
            }
        });
    }

    // GROUP BY names primary key columns in their declared order, from the first, skipping only
    // columns WHERE fixes to one value, and covers the whole partition key.
    static Optional<AutoString8> plan_group_by(const Select& stmt, const schema::Table& tbl, DynamicArray<U64>& group_by) {
        DynamicArray<U64> key;
        for (U64 ci : tbl.partition_key_col_indices) {
            push_back(key, ci);
        }
        for (U64 ci : tbl.clustering_key_col_indices) {
            push_back(key, ci);
        }
        auto names = [&](const AutoString8& name, U64 ci) {
            Optional<U64> found = schema::find_column(tbl, name);
            return found && *found == ci;
        };
        auto fixed = [&](U64 ci) {
            if (!stmt.where) {
                return false;
            }
            for (const auto& rel : stmt.where->relations) {
                if (type_matches_tag<WhereClause::ColumnExpressionRelation>(rel.value)) {
                    const auto& r = get<WhereClause::ColumnExpressionRelation>(rel.value);
                    if (r.operator_ == Operator::eq && names(r.column.identifier, ci)) {
                        return true;
                    }
                } else if (type_matches_tag<WhereClause::TupleExpressionRelation>(rel.value)) {
                    const auto& r = get<WhereClause::TupleExpressionRelation>(rel.value);
                    for (const auto& c : r.columns) {
                        if (r.operator_ == Operator::eq && names(c.identifier, ci)) {
                            return true;
                        }
                    }
                }
            }
            return false;
        };
        U64 next = 0;
        for (const auto& column : stmt.group_by->columns) {
            Optional<U64> ci = schema::find_column(tbl, column.identifier);
            if (!ci) {
                return AutoString8("Undefined column name ") + column.identifier;
            }
            if (tbl.cols[*ci].key_kind == schema::KeyKind::None) {
                return AutoString8("Group by is currently only supported on the columns of the PRIMARY KEY, got ") + column.identifier;
            }
            while (next < key.length && key[next] != *ci && fixed(key[next])) {
                next++;
            }
            if (next == key.length || key[next] != *ci) {
                return AutoString8("Group by currently only support groups of columns following their declared order in the PRIMARY KEY");
            }
            next++;
        }
        if (next < tbl.partition_key_col_indices.length) {
            return AutoString8("Group by is not supported on only a part of the partition key");
        }
        if (stmt.transform && *stmt.transform == Select::Transform::UNIQUE && next > tbl.partition_key_col_indices.length) {
            return AutoString8("Grouping on clustering columns is not allowed for SELECT DISTINCT queries");
        }
        for (U64 i = 0; i < next; i++) {
            push_back(group_by, key[i]);
        }
        return {};
    }

    // Lowers the selection into `projection`; SELECT * selects the table's columns. False with
    // `result` set when a selector is invalid.
    static bool lower_selection(const Select& stmt, const schema::Table& tbl, const EvalContext& ctx, ProjectionPlan& projection, PlanResult& result) {
        SelectionLowering lowering{.tbl = tbl, .ctx = ctx, .projection = projection, .result = result};
        for (const auto& sc : stmt.select.clauses) {
            AutoString8   label;
            Optional<U32> node = lower_selector(lowering, sc.column, false, label);
            if (!node) {
                return false;
            }
            push_back(projection.outputs, *node);
            push_back(projection.labels, move(label));
        }
        if (projection.outputs.length == 0) {
            for (U64 ci : tbl.select_star_col_indices) {
                push_back(projection.nodes, SelectNode{.value = SelectNode::Column{ci}, .type = tbl.cols[ci].type});
                push_back(projection.outputs, U32(projection.nodes.length - 1));
                push_back(projection.labels, AutoString8(tbl.cols[ci].name));
            }
        }
        return true;
    }

    Optional<ProjectionPlan> plan_projection(const Select& stmt, const schema::Table& tbl, const EvalContext& ctx) {
        ProjectionPlan projection;
        PlanResult     result;
        if (!lower_selection(stmt, tbl, ctx, projection, result)) {
            return {};
        }
        return projection;
    }

    SelectPlan plan_select(const Select& stmt, const schema::Table& tbl, const EvalContext& ctx) {
        SelectPlan plan{};

        if (stmt.where && where_has_unset_binding(*stmt.where, ctx)) {
            if (Optional<AutoString8> nested = where_nested_literal_error(*stmt.where, tbl, ctx)) {
                plan.result.error   = PlanError::Invalid;
                plan.result.context = move(*nested);
                return plan;
            }
            plan.result.error = PlanError::UnsetValueInWhere;
            return plan;
        }

        if (stmt.where) {
            if (Optional<AutoString8> col = where_null_key_column(*stmt.where, tbl)) {
                plan.result.error   = PlanError::Invalid;
                plan.result.context = AutoString8("Invalid null value in condition for column ") + *col;
                return plan;
            }
            if (Optional<AutoString8> err = where_relation_error(*stmt.where, tbl, ctx)) {
                plan.result.error   = PlanError::Invalid;
                plan.result.context = move(*err);
                return plan;
            }
        }

        if (stmt.where && where_has_null_counter_predicate(*stmt.where, tbl)) {
            plan.result.error = PlanError::NullValueForCounter;
            return plan;
        }

        if (stmt.where && where_has_slice_on_duration(*stmt.where, tbl)) {
            plan.result.error = PlanError::SliceOnDuration;
            return plan;
        }

        if (stmt.where) {
            auto [loc, flt] = build_row_locator(*stmt.where, tbl, ctx);
            plan.locator    = move(loc);
            plan.filter     = move(flt);
            if (Optional<AutoString8> err = oversized_lookup_error(plan.locator, tbl)) {
                plan.result.error   = PlanError::Invalid;
                plan.result.context = move(*err);
                return plan;
            }
        }

        // @note DISTINCT restricts to per-partition projection, so WHERE must address whole
        // partitions only (partition key components or static columns).
        if (stmt.where && stmt.transform && *stmt.transform == Select::Transform::UNIQUE) {
            for (const auto& rel : stmt.where->relations) {
                bool ok = visit(rel.value, [&](const auto& r) -> bool {
                    using T        = RemoveCVRef<decltype(r)>;
                    auto check_col = [&](const AutoString8& ident) -> bool {
                        if (find_pk_position(tbl, ident)) {
                            return true;
                        }
                        Optional<U64> ci = schema::find_column(tbl, ident);
                        return ci && tbl.cols[*ci].is_static;
                    };
                    if constexpr (SameAs<T, WhereClause::ColumnExpressionRelation>) {
                        return check_col(r.column.identifier);
                    } else if constexpr (SameAs<T, WhereClause::TupleExpressionRelation>) {
                        for (U64 i = 0; i < r.columns.length; i++) {
                            if (!check_col(r.columns[i].identifier)) {
                                return false;
                            }
                        }
                        return true;
                    } else {
                        return true;
                    }
                });
                if (!ok) {
                    plan.result.error = PlanError::DistinctRestrictionInvalid;
                    return plan;
                }
            }
        }

        if (stmt.transform && *stmt.transform == Select::Transform::UNIQUE) {
            bool key_range = !plan.locator.pk.is_equality && !plan.locator.pk.has_in && plan.locator.pk.in_values.length == 0;
            if (Optional<AutoString8> err = distinct_selection_error(stmt.select, tbl, key_range)) {
                plan.result.error   = PlanError::Invalid;
                plan.result.context = move(*err);
                return plan;
            }
        }

        if (!stmt.allow_filtering && plan.filter.chain_violation != PlanError::None) {
            plan.result.error   = plan.filter.chain_violation;
            plan.result.context = move(plan.filter.chain_violation_message);
            return plan;
        }

        if (!stmt.allow_filtering && plan.filter.needs_allow_filtering) {
            if (stmt.where && clustering_element_restriction(*stmt.where, tbl)) {
                plan.result.error   = PlanError::Invalid;
                plan.result.context = AutoString8("Clustering column restrictions require the use of secondary indices or filtering for map-element restrictions and for the following operators: CONTAINS, CONTAINS KEY, LIKE, ANN");
                return plan;
            }
            plan.result.error = PlanError::RequiresAllowFiltering;
            return plan;
        }

        if (stmt.order_by && stmt.order_by->columns.length > 0) {
            // ORDER BY requires the partition key to be fully restricted (eq or IN) so
            // the scan stays within partitions whose iteration we can deterministically
            // order.
            if (!plan.locator.pk.is_equality && !plan.locator.pk.has_in && plan.locator.pk.in_values.length == 0) {
                plan.result.error   = PlanError::Invalid;
                plan.result.context = AutoString8("ORDER BY is only supported when the partition key is restricted by an EQ or an IN.");
                return plan;
            }
            // @note ORDER BY column[0] may sit anywhere from CK[0] through the last
            // equality-restricted CK position; columns past it must follow CK order
            // positionally.
            String8 first_name(stmt.order_by->columns[0].column.identifier.c_str, stmt.order_by->columns[0].column.identifier.length);
            U64     ck_start = MAX_U64;
            for (U64 p = 0; p < tbl.clustering_key_col_indices.length; p++) {
                if (tbl.cols[tbl.clustering_key_col_indices[p]].name == first_name) {
                    ck_start = p;
                    break;
                }
            }
            if (ck_start == MAX_U64 || ck_start > plan.locator.ck_eq_prefix_len) {
                plan.result.error   = PlanError::OrderByOnNonClusteringColumn;
                plan.result.context = AutoString8(first_name);
                return plan;
            }

            // @note each ORDER BY direction must either match or invert the table's
            // CLUSTERING ORDER, and the choice must be uniform across the list.
            // reverse_clustering is true exactly when every column inverts.
            Optional<bool> opposite_decision;
            for (U64 i = 0; i < stmt.order_by->columns.length; i++) {
                const auto& col_order = stmt.order_by->columns[i];
                String8     name(col_order.column.identifier.c_str, col_order.column.identifier.length);
                U64         ck_pos = ck_start + i;
                if (ck_pos >= tbl.clustering_key_col_indices.length || tbl.cols[tbl.clustering_key_col_indices[ck_pos]].name != name) {
                    plan.result.error   = PlanError::OrderByOnNonClusteringColumn;
                    plan.result.context = AutoString8(name);
                    return plan;
                }
                Sort tbl_order   = tbl.cols[tbl.clustering_key_col_indices[ck_pos]].clustering_order;
                bool is_opposite = (col_order.sort != tbl_order);
                if (opposite_decision && *opposite_decision != is_opposite) {
                    plan.result.error = PlanError::OrderByOnNonClusteringColumn;
                    return plan;
                }
                opposite_decision = is_opposite;
            }
            plan.locator.reverse_clustering = opposite_decision.has_value() && *opposite_decision;
        }

        if (stmt.group_by) {
            if (auto err = plan_group_by(stmt, tbl, plan.group_by)) {
                plan.result.error   = PlanError::Invalid;
                plan.result.context = move(*err);
                return plan;
            }
        }

        if (!lower_selection(stmt, tbl, ctx, plan.projection, plan.result)) {
            return plan;
        }

        auto add_needed = [&](U64 ci) {
            for (U64 i = 0; i < plan.projection.needed_cols.length; i++) {
                if (plan.projection.needed_cols[i] == ci) {
                    return;
                }
            }
            push_back(plan.projection.needed_cols, ci);
        };
        for (const auto& node : plan.projection.nodes) {
            if (type_matches_tag<SelectNode::Column>(node.value)) {
                add_needed(get<SelectNode::Column>(node.value).col_idx);
            } else if (type_matches_tag<SelectNode::CellMeta>(node.value)) {
                add_needed(get<SelectNode::CellMeta>(node.value).col_idx);
            }
        }
        auto add_needed_by_name = [&](const AutoString8& ident) {
            if (Optional<U64> ci = schema::find_column(tbl, ident); ci) {
                add_needed(*ci);
            }
        };
        for (const auto& rel : plan.filter.predicates) {
            visit(rel.value, [&](const auto& r) {
                using T = RemoveCVRef<decltype(r)>;
                if constexpr (SameAs<T, WhereClause::ColumnExpressionRelation>) {
                    add_needed_by_name(r.column.identifier);
                } else if constexpr (SameAs<T, WhereClause::TupleExpressionRelation>) {
                    for (U64 i = 0; i < r.columns.length; i++) {
                        add_needed_by_name(r.columns[i].identifier);
                    }
                } else if constexpr (SameAs<T, WhereClause::SubscriptedRelation>) {
                    add_needed_by_name(r.column.identifier);
                }
            });
        }

        return plan;
    }

    static PlanResult validate_mutation_where(const WhereClause& where, const schema::Table& tbl) {
        for (const auto& rel : where.relations) {
            if (!type_matches_tag<WhereClause::ColumnExpressionRelation>(rel.value)) {
                continue;
            }
            const auto& cer    = get<WhereClause::ColumnExpressionRelation>(rel.value);
            auto        pk_pos = find_pk_position(tbl, cer.column.identifier);
            auto        ck_pos = find_ck_position(tbl, cer.column.identifier);

            if (!schema::find_column(tbl, cer.column.identifier)) {
                return {PlanError::ColumnNotFound, AutoString8(cer.column.identifier)};
            }
            if (!pk_pos && !ck_pos) {
                return {PlanError::NonKeyColumnInMutationWhere, AutoString8(cer.column.identifier)};
            }
            if (ck_pos && (cer.operator_ == Operator::contains || cer.operator_ == Operator::contains_key)) {
                return {PlanError::Invalid, AutoString8("Cannot restrict clustering column ") + cer.column.identifier + " by a " + (cer.operator_ == Operator::contains ? "CONTAINS" : "CONTAINS KEY") + " relation in a modification statement"};
            }
            if (static_cast<bool>(pk_pos) && cer.operator_ != Operator::eq && cer.operator_ != Operator::in) {
                AutoString8 op_name;
                switch (cer.operator_) {
                    case Operator::lt:
                        op_name = AutoString8("LT");
                        break;
                    case Operator::gt:
                        op_name = AutoString8("GT");
                        break;
                    case Operator::le:
                        op_name = AutoString8("LTE");
                        break;
                    case Operator::ge:
                        op_name = AutoString8("GTE");
                        break;
                    case Operator::ne:
                        op_name = AutoString8("NEQ");
                        break;
                    case Operator::contains:
                        op_name = AutoString8("CONTAINS");
                        break;
                    case Operator::contains_key:
                        op_name = AutoString8("CONTAINS KEY");
                        break;
                    default:
                        op_name = AutoString8("UNKNOWN");
                        break;
                }
                return {PlanError::NonEqInOnPartitionKeyMutation, move(op_name)};
            }
        }
        return {PlanError::None, {}};
    }

    // A term as a statement spells it, for messages; only constants are spelled out.
    static AutoString8 term_text(const Term& term) {
        if (!type_matches_tag<Literal>(term.value)) {
            return AutoString8("?");
        }
        const Literal& lit = get<Literal>(term.value);
        if (type_matches_tag<AutoString8>(lit.value)) {
            return AutoString8("'") + get<AutoString8>(lit.value) + AutoString8("'");
        }
        return constant_text(lit);
    }

    // Whether an IF condition reads a regular column, which needs the row's full clustering key.
    static bool condition_reads_row(const Optional<IfClause>& if_, const schema::Table& tbl) {
        if (!if_ || !type_matches_tag<IfConditions>(*if_)) {
            return false;
        }
        for (const Condition& c : get<IfConditions>(*if_).conditions) {
            Optional<U64> ci = schema::find_column(tbl, c.selection.column.identifier);
            if (ci && !tbl.cols[*ci].is_static && tbl.cols[*ci].key_kind == schema::KeyKind::None) {
                return true;
            }
        }
        return false;
    }

    MutationPlan plan_update(const Update& stmt, const schema::Table& tbl, const EvalContext& ctx) {
        MutationPlan plan{};

        if (where_has_unset_binding(stmt.where, ctx)) {
            plan.result.error = PlanError::UnsetValueInWhere;
            return plan;
        }
        if (Optional<AutoString8> col = where_null_key_column(stmt.where, tbl)) {
            plan.result.error   = PlanError::Invalid;
            plan.result.context = AutoString8("Invalid null value in condition for column ") + *col;
            return plan;
        }
        if (Optional<AutoString8> err = where_relation_error(stmt.where, tbl, ctx)) {
            plan.result.error   = PlanError::Invalid;
            plan.result.context = move(*err);
            return plan;
        }

        for (const auto& rel : stmt.where.relations) {
            if (type_matches_tag<WhereClause::TokenRelation>(rel.value)) {
                plan.result.error = PlanError::TokenFunctionInMutation;
                return plan;
            }
        }

        if (auto wr = validate_mutation_where(stmt.where, tbl); wr.error != PlanError::None) {
            plan.result = move(wr);
            return plan;
        }

        // Check for duplicate column assignments. Cassandra allows a collection column to be
        // targeted more than once in the same UPDATE (`m[2] = 7, m[2] = 8`, `s = s + {…}, s = s - {…}`)
        // — the collection-apply path below merges same-timestamp writes/deletes to the same
        // key/element instead of naively overwriting. Scalar and counter columns still reject
        // a repeat: there's no collection merge semantics to fall back on.
        for (U64 i = 0; i < stmt.assignments.length; i++) {
            for (U64 j = 0; j < i; j++) {
                if (stmt.assignments[i].target.column.identifier != stmt.assignments[j].target.column.identifier) {
                    continue;
                }
                Optional<U64> dup_col_idx = schema::find_column(tbl, stmt.assignments[i].target.column.identifier);
                if (dup_col_idx && (col_is_collection(tbl.cols[*dup_col_idx]) || col_is_non_frozen_udt(tbl.cols[*dup_col_idx]))) {
                    continue;
                }
                plan.result.error   = PlanError::DuplicateColumnInMutation;
                plan.result.context = AutoString8(stmt.assignments[i].target.column.identifier);
                return plan;
            }
        }

        {
            auto [loc, flt] = build_row_locator(stmt.where, tbl, ctx);
            plan.locator    = move(loc);
            plan.filter     = move(flt);
        }

        if (!plan.locator.pk.is_equality && plan.locator.pk.in_values.length == 0 && !plan.locator.pk.has_in) {
            plan.result.error   = PlanError::MissingPartitionKey;
            plan.result.context = AutoString8(tbl.cols[tbl.partition_key_col_indices[0]].name);
            return plan;
        }

        // Process assignments first to determine if CK is required.
        // Static-only updates don't need the clustering key.
        bool has_non_static_assignment = false;
        for (const auto& assign : stmt.assignments) {
            Optional<U64> col_idx = schema::find_column(tbl, assign.target.column.identifier);
            if (!col_idx) {
                plan.result.error   = PlanError::ColumnNotFound;
                plan.result.context = AutoString8(assign.target.column.identifier);
                return plan;
            }

            const schema::Column& col           = tbl.cols[*col_idx];
            bool                  is_counter    = col_is_counter(col);
            bool                  is_collection = col_is_collection(col);

            // Reject incompatible TypeHints on the RHS so e.g. `SET d = (int)3`
            // when d is double surfaces a type error instead of silently writing.
            if (type_matches_tag<type::Basic>(col.type.value)) {
                if (auto hint = outer_type_hint_basic(assign.value)) {
                    type::Basic dest = get<type::Basic>(col.type.value);
                    if (!type_compatible_for_assignment(*hint, dest)) {
                        plan.result.error   = PlanError::TypeMismatch;
                        plan.result.context = AutoString8("Cannot assign value of type ") + AutoString8(to_str(*hint))
                                            + AutoString8(" to column ") + AutoString8(col.name)
                                            + AutoString8(" of type ") + AutoString8(to_str(dest));
                        return plan;
                    }
                }
            }

            if (assign.target.access && type_matches_tag<SimpleSelection::FieldAccess>(*assign.target.access)) {
                const AutoString8&  field = get<SimpleSelection::FieldAccess>(*assign.target.access).field;
                AutoString8         text  = AutoString8(col.name) + "." + field + " = " + (type_matches_tag<Literal>(assign.value.value) ? term_text(Term{.value = get<Literal>(assign.value.value)}) : AutoString8("?"));
                schema::Result<U64> pos   = udt_field_position(col, field, false, text);
                if (pos.error != schema::Error::None) {
                    plan.result.error   = PlanError::Invalid;
                    plan.result.context = AutoString8(pos.message);
                    return plan;
                }
                if (twi_has_column_ref(assign.value)) {
                    plan.result.error   = PlanError::Invalid;
                    plan.result.context = AutoString8("Field assignment must not reference other columns: ") + col.name;
                    return plan;
                }
                CollectionPatch patch;
                patch.op    = CollectionPatch::Op::FieldSet;
                patch.key   = Evaluated{Literal{S64(pos.value)}};
                patch.value = evaluate(assign.value, ctx);
                if (type_matches_tag<Literal>(patch.value.value) && type_matches_tag<Unset>(get<Literal>(patch.value.value).value)) {
                    continue;
                }
                const type::Type& field_type = get<type::UdtRef>(col.type.value).udt->field_types[pos.value];
                if (Optional<AutoString8> err = value_type_error(patch.value, field, field_type, ctx)) {
                    plan.result.error   = PlanError::Invalid;
                    plan.result.context = move(*err);
                    return plan;
                }
                if (!col.is_static) {
                    has_non_static_assignment = true;
                }
                push_back(plan.spec.updates, ColumnUpdate{*col_idx, TaggedUnion<Evaluated, TermWithIdentifiers, CollectionPatch>{move(patch)}});
                continue;
            }
            if (assign.target.access && is_frozen_collection(col.type) && type_matches_tag<SimpleSelection::Subscript>(*assign.target.access)) {
                plan.result.error   = PlanError::Invalid;
                plan.result.context = AutoString8("Invalid operation (") + AutoString8(col.name) + AutoString8("[") + term_text(get<SimpleSelection::Subscript>(*assign.target.access).index) + AutoString8("] = ")
                                    + (type_matches_tag<Literal>(assign.value.value) ? term_text(Term{.value = get<Literal>(assign.value.value)}) : AutoString8("?")) + AutoString8(") for frozen collection column ") + AutoString8(col.name);
                return plan;
            }
            if (assign.target.access) {
                if (!is_collection) {
                    plan.result.error   = PlanError::InvalidSubscriptTarget;
                    plan.result.context = AutoString8("Element-based access is only supported on collection columns: ") + col.name;
                    return plan;
                }
                if (type_matches_tag<type::Set>(col.type.value)) {
                    plan.result.error   = PlanError::InvalidSubscriptTarget;
                    plan.result.context = AutoString8("Subscript-based assignment is not supported on sets: ") + col.name;
                    return plan;
                }
                if (type_matches_tag<SimpleSelection::FieldAccess>(*assign.target.access)) {
                    plan.result.error   = PlanError::InvalidSubscriptTarget;
                    plan.result.context = AutoString8("Field access on non-UDT column: ") + col.name;
                    return plan;
                }
                if (twi_has_column_ref(assign.value)) {
                    plan.result.error   = PlanError::InvalidCollectionMutation;
                    plan.result.context = AutoString8("Element-based assignment must not reference other columns: ") + col.name;
                    return plan;
                }
                const auto&     sub_term = get<SimpleSelection::Subscript>(*assign.target.access);
                CollectionPatch patch;
                patch.op    = CollectionPatch::Op::SubscriptSet;
                patch.key   = evaluate(sub_term.index, ctx);
                patch.value = evaluate(assign.value, ctx);
                if (type_matches_tag<Literal>(patch.key.value) && type_matches_tag<Unset>(get<Literal>(patch.key.value).value)) {
                    plan.result.error   = PlanError::UnsetSubscriptValue;
                    plan.result.context = AutoString8(col.name);
                    return plan;
                }
                if (type_matches_tag<Literal>(patch.value.value) && type_matches_tag<Unset>(get<Literal>(patch.value.value).value)) {
                    continue;
                }
                if (!col.is_static) {
                    has_non_static_assignment = true;
                }
                push_back(plan.spec.updates, ColumnUpdate{*col_idx, TaggedUnion<Evaluated, TermWithIdentifiers, CollectionPatch>{move(patch)}});
                continue;
            }

            auto cf = match_compound_form(assign.value, col.name);
            if (cf && !is_counter) {
                if (!is_collection) {
                    plan.result.error   = PlanError::CounterOperationOnNonCounter;
                    plan.result.context = AutoString8(col.name);
                    return plan;
                }
                if (is_frozen_collection(col.type)) {
                    plan.result.error   = PlanError::Invalid;
                    plan.result.context = AutoString8("Invalid operation for frozen collection column ") + AutoString8(col.name);
                    return plan;
                }
                bool            is_list = type_matches_tag<type::List>(col.type.value);
                bool            is_map  = type_matches_tag<type::Map>(col.type.value);
                CollectionPatch patch;
                if (cf->op == ArithmeticOperator::plus) {
                    // @note `X + s` / `X + m` is equivalent to append for set/map; only list distinguishes prepend.
                    if (cf->col_on_left || !is_list) {
                        patch.op = CollectionPatch::Op::Append;
                    } else {
                        patch.op = CollectionPatch::Op::Prepend;
                    }
                } else if (cf->op == ArithmeticOperator::minus) {
                    if (!cf->col_on_left) {
                        plan.result.error   = PlanError::InvalidCollectionMutation;
                        plan.result.context = AutoString8("Subtraction with a collection on the right is not supported: ") + col.name;
                        return plan;
                    }
                    patch.op = CollectionPatch::Op::Subtract;
                } else {
                    plan.result.error   = PlanError::InvalidCollectionMutation;
                    plan.result.context = AutoString8("Only + and - are valid compound operators on collections: ") + col.name;
                    return plan;
                }
                patch.value = evaluate(*cf->other, ctx);
                if (type_matches_tag<Literal>(patch.value.value) && type_matches_tag<Unset>(get<Literal>(patch.value.value).value)) {
                    continue;
                }
                // @note `Map - X` expects `set<map.key>` on the RHS; all other compound forms take the column's own type.
                bool rhs_ok = (is_map && patch.op == CollectionPatch::Op::Subtract)
                                ? io::can_write_evaluated_as_column_value(patch.value, type::create_set(get<type::Map>(col.type.value).key), ctx)
                                : io::can_write_evaluated_as_column_value(patch.value, col.type, ctx);
                if (!rhs_ok) {
                    plan.result.error   = PlanError::InvalidCollectionMutation;
                    plan.result.context = AutoString8("Incompatible right-hand side collection for ") + col.name;
                    return plan;
                }
                if (!col.is_static) {
                    has_non_static_assignment = true;
                }
                push_back(plan.spec.updates, ColumnUpdate{*col_idx, TaggedUnion<Evaluated, TermWithIdentifiers, CollectionPatch>{move(patch)}});
                continue;
            }

            bool has_col_ref = twi_has_column_ref(assign.value);
            if (has_col_ref && !is_counter) {
                plan.result.error   = PlanError::CounterOperationOnNonCounter;
                plan.result.context = AutoString8(col.name);
                return plan;
            }
            bool is_increment_form = cf && cf->col_on_left && (cf->op == ArithmeticOperator::plus || cf->op == ArithmeticOperator::minus);
            if (is_counter && !is_increment_form) {
                plan.result.error   = PlanError::CounterAssignmentNotIncrement;
                plan.result.context = AutoString8(col.name);
                return plan;
            }
            if (!col.is_static) {
                has_non_static_assignment = true;
            }
            if (has_col_ref) {
                push_back(plan.spec.updates, ColumnUpdate{*col_idx, TaggedUnion<Evaluated, TermWithIdentifiers, CollectionPatch>{assign.value}});
            } else {
                push_back(plan.spec.updates, ColumnUpdate{*col_idx, TaggedUnion<Evaluated, TermWithIdentifiers, CollectionPatch>{evaluate(assign.value, ctx)}});
            }
        }

        if (tbl.clustering_key_col_indices.length > 0) {
            bool ck_specified = plan.locator.ck.is_equality || plan.locator.ck.in_values.length > 0 || plan.locator.ck.has_in;
            if (!ck_specified && has_non_static_assignment) {
                plan.result.error   = PlanError::MissingClusteringKey;
                plan.result.context = AutoString8(tbl.cols[tbl.clustering_key_col_indices[0]].name);
                return plan;
            }
            if (ck_specified && !has_non_static_assignment && !condition_reads_row(stmt.if_, tbl)) {
                plan.result.error = PlanError::StaticOnlyUpdateWithCK;
                return plan;
            }
        }

        // @note kept so an upsert can populate key columns on a new row.
        for (const auto& rel : stmt.where.relations) {
            visit(rel.value, [&](const auto& r) {
                using R = RemoveCVRef<decltype(r)>;
                if constexpr (SameAs<R, WhereClause::ColumnExpressionRelation>) {
                    if (r.operator_ == Operator::eq) {
                        if (auto pk_pos = find_pk_position(tbl, r.column.identifier)) {
                            U64 pk_ci = tbl.partition_key_col_indices[*pk_pos];
                            push_back(plan.spec.updates, ColumnUpdate{pk_ci, TaggedUnion<Evaluated, TermWithIdentifiers, CollectionPatch>{evaluate(r.value, ctx)}});
                        }
                        if (auto ck_pos = find_ck_position(tbl, r.column.identifier)) {
                            U64 ck_ci = tbl.clustering_key_col_indices[*ck_pos];
                            push_back(plan.spec.updates, ColumnUpdate{ck_ci, TaggedUnion<Evaluated, TermWithIdentifiers, CollectionPatch>{evaluate(r.value, ctx)}});
                        }
                    }
                }
            });
        }

        return plan;
    }

    MutationPlan plan_delete(const Delete& stmt, const schema::Table& tbl, const EvalContext& ctx) {
        MutationPlan plan{};

        if (where_has_unset_binding(stmt.where, ctx)) {
            plan.result.error = PlanError::UnsetValueInWhere;
            return plan;
        }
        if (Optional<AutoString8> col = where_null_key_column(stmt.where, tbl)) {
            plan.result.error   = PlanError::Invalid;
            plan.result.context = AutoString8("Invalid null value in condition for column ") + *col;
            return plan;
        }
        if (Optional<AutoString8> err = where_relation_error(stmt.where, tbl, ctx)) {
            plan.result.error   = PlanError::Invalid;
            plan.result.context = move(*err);
            return plan;
        }

        for (const auto& rel : stmt.where.relations) {
            if (type_matches_tag<WhereClause::TokenRelation>(rel.value)) {
                plan.result.error = PlanError::TokenFunctionInMutation;
                return plan;
            }
        }

        if (auto wr = validate_mutation_where(stmt.where, tbl); wr.error != PlanError::None) {
            plan.result = move(wr);
            return plan;
        }

        {
            auto [loc, flt] = build_row_locator(stmt.where, tbl, ctx);
            plan.locator    = move(loc);
            plan.filter     = move(flt);
        }

        if (!plan.locator.pk.is_equality && plan.locator.pk.in_values.length == 0 && !plan.locator.pk.has_in) {
            plan.result.error   = PlanError::MissingPartitionKey;
            plan.result.context = AutoString8(tbl.cols[tbl.partition_key_col_indices[0]].name);
            return plan;
        }

        bool ck_specified = plan.locator.ck.is_equality || plan.locator.ck.in_values.length > 0 || plan.locator.ck.has_in || plan.locator.ck.has_begin || plan.locator.ck.has_end;

        if (stmt.selections.length == 0) {
            plan.spec.is_full_delete = true;
        } else {
            bool is_static_only = true;
            for (const auto& sel : stmt.selections) {
                Optional<U64> col_idx = schema::find_column(tbl, sel.column.identifier);
                if (!col_idx) {
                    plan.result.error   = PlanError::ColumnNotFound;
                    plan.result.context = AutoString8(sel.column.identifier);
                    return plan;
                }
                const schema::Column& col = tbl.cols[*col_idx];
                if (!col.is_static) {
                    is_static_only = false;
                }
                if (col.key_kind != schema::KeyKind::None) {
                    plan.result.error   = PlanError::InvalidSubscriptTarget;
                    plan.result.context = AutoString8("Invalid deletion of primary key part ") + AutoString8(col.name);
                    return plan;
                }
                if (sel.access && type_matches_tag<SimpleSelection::FieldAccess>(*sel.access)) {
                    schema::Result<U64> pos = udt_field_position(col, get<SimpleSelection::FieldAccess>(*sel.access).field, true, "");
                    if (pos.error != schema::Error::None) {
                        plan.result.error   = PlanError::Invalid;
                        plan.result.context = AutoString8(pos.message);
                        return plan;
                    }
                    CollectionPatch patch;
                    patch.op  = CollectionPatch::Op::FieldDelete;
                    patch.key = Evaluated{Literal{S64(pos.value)}};
                    push_back(plan.spec.updates, ColumnUpdate{*col_idx, TaggedUnion<Evaluated, TermWithIdentifiers, CollectionPatch>{move(patch)}});
                    continue;
                }
                if (sel.access && is_frozen_collection(col.type)) {
                    plan.result.error   = PlanError::Invalid;
                    plan.result.context = AutoString8("Invalid deletion operation for frozen collection column ") + col.name;
                    return plan;
                }
                if (sel.access) {
                    if (!col_is_collection(col)) {
                        plan.result.error   = PlanError::InvalidSubscriptTarget;
                        plan.result.context = AutoString8("Element-based access is only supported on collection columns: ") + col.name;
                        return plan;
                    }
                    if (type_matches_tag<SimpleSelection::FieldAccess>(*sel.access)) {
                        plan.result.error   = PlanError::InvalidSubscriptTarget;
                        plan.result.context = AutoString8("Field access on non-UDT column: ") + col.name;
                        return plan;
                    }
                    const auto&     sub_term = get<SimpleSelection::Subscript>(*sel.access);
                    CollectionPatch patch;
                    patch.op  = CollectionPatch::Op::SubscriptDelete;
                    patch.key = evaluate(sub_term.index, ctx);
                    if (type_matches_tag<Literal>(patch.key.value) && type_matches_tag<Unset>(get<Literal>(patch.key.value).value)) {
                        // @note Cassandra rejects UNSET map key but silently no-ops UNSET list index.
                        if (type_matches_tag<type::List>(col.type.value)) {
                            continue;
                        }
                        plan.result.error   = PlanError::UnsetSubscriptValue;
                        plan.result.context = AutoString8(col.name);
                        return plan;
                    }
                    push_back(plan.spec.updates, ColumnUpdate{*col_idx, TaggedUnion<Evaluated, TermWithIdentifiers, CollectionPatch>{move(patch)}});
                    continue;
                }
                push_back(plan.spec.updates, ColumnUpdate{*col_idx, TaggedUnion<Evaluated, TermWithIdentifiers, CollectionPatch>{Evaluated{Literal{Null{}}}}});
            }

            if (is_static_only && ck_specified && !condition_reads_row(stmt.if_, tbl)) {
                plan.result.error = PlanError::StaticOnlyDeleteWithCK;
                return plan;
            }

            bool has_ck_range = (plan.locator.ck.has_begin || plan.locator.ck.has_end) && !plan.locator.ck.is_equality;
            if (!is_static_only && has_ck_range) {
                plan.result.error = PlanError::RangeDeletionOnSpecificColumns;
                return plan;
            }
        }

        // Skip CK check if the PK IN list is empty — the mutation is guaranteed to be a no-op.
        bool pk_will_be_empty = plan.locator.pk.has_in && plan.locator.pk.in_values.length == 0;
        // Range or full-partition deletes are valid even without CK equality/IN.
        // Missing CK only applies to column-level (non-static) deletes that need a specific row.
        bool needs_ck = !plan.spec.is_full_delete && !pk_will_be_empty;
        if (needs_ck && tbl.clustering_key_col_indices.length > 0 && !ck_specified) {
            bool all_static = true;
            for (const auto& upd : plan.spec.updates) {
                if (upd.col_idx < tbl.cols.length && !tbl.cols[upd.col_idx].is_static) {
                    all_static = false;
                    break;
                }
            }
            if (!all_static) {
                plan.result.error   = PlanError::Invalid;
                plan.result.context = AutoString8("DELETE statements must restrict all PRIMARY KEY columns with equality relations in order to delete non static columns");
                return plan;
            }
        }

        return plan;
    }

    Optional<engine::Failure> plan_failure(const PlanResult& result) {
        switch (result.error) {
            case PlanError::None:
                return {};
            case PlanError::RequiresAllowFiltering:
                return engine::Failure{
                    .kind    = engine::FailureKind::Invalid,
                    .message = AutoString8("Cannot execute this query as it might involve data filtering and thus may have unpredictable performance. If you want to execute this query despite the performance unpredictability, use ALLOW FILTERING"),
                };
            case PlanError::ClusteringRestrictedAfterNonEq:
            case PlanError::ClusteringRestrictedWithoutPrefix: {
                return engine::invalid(AutoString8(result.context));
            }
            case PlanError::MissingPartitionKey: {
                return engine::invalid("Some partition key parts are missing: " + result.context);
            }
            case PlanError::MissingClusteringKey: {
                return engine::invalid("Some clustering keys are missing: " + result.context);
            }
            case PlanError::StaticOnlyUpdateWithCK:
                return engine::Failure{
                    .kind    = engine::FailureKind::Invalid,
                    .message = AutoString8("Invalid restrictions on clustering columns since the UPDATE statement modifies only static columns"),
                };
            case PlanError::StaticOnlyDeleteWithCK:
                return engine::Failure{
                    .kind    = engine::FailureKind::Invalid,
                    .message = AutoString8("Invalid restrictions on clustering columns since the DELETE statement modifies only static columns"),
                };
            case PlanError::RangeDeletionOnSpecificColumns:
                return engine::Failure{
                    .kind    = engine::FailureKind::Invalid,
                    .message = AutoString8("Range deletions are not supported for specific columns"),
                };
            case PlanError::OrderByOnNonClusteringColumn: {
                return engine::invalid("Order by is currently only supported on the clustered columns of the PRIMARY KEY, got " + result.context);
            }
            case PlanError::ColumnNotFound: {
                return engine::invalid("Undefined column name " + result.context);
            }
            case PlanError::TypeMismatch: {
                return engine::invalid(result.context.length > 0 ? AutoString8(result.context) : AutoString8("Type mismatch for key column"));
            }
            case PlanError::TokenFunctionInMutation:
                return engine::Failure{
                    .kind    = engine::FailureKind::Invalid,
                    .message = AutoString8("The token function cannot be used in WHERE clauses for UPDATE"),
                };
            case PlanError::DuplicateColumnInMutation: {
                return engine::invalid("Column " + result.context + " is assigned twice in UPDATE");
            }
            case PlanError::NonKeyColumnInMutationWhere: {
                return engine::invalid("Non PRIMARY KEY columns found in where clause: " + result.context);
            }
            case PlanError::NonEqInOnPartitionKeyMutation: {
                AutoString8 message{"Only EQ and IN relation are supported on the partition key (unless you use the token() function)"};
                if (result.context.length > 0) {
                    message = message + " — " + result.context + " is not supported";
                }
                return engine::invalid(move(message));
            }
            case PlanError::CounterOperationOnNonCounter: {
                return engine::invalid("Invalid operation for non counter column " + result.context);
            }
            case PlanError::CounterAssignmentNotIncrement: {
                return engine::invalid("Invalid operation for counter column " + result.context);
            }
            case PlanError::NullValueForCounter:
                return engine::Failure{
                    .kind    = engine::FailureKind::Invalid,
                    .message = AutoString8("Invalid null value for counter increment/decrement"),
                };
            case PlanError::SliceOnDuration:
                return engine::invalid(AutoString8("Slice restrictions are not supported on duration columns"));
            case PlanError::DistinctRestrictionInvalid:
                return engine::Failure{
                    .kind    = engine::FailureKind::Invalid,
                    .message = AutoString8("SELECT DISTINCT with WHERE clause only supports restriction by partition key and/or static columns."),
                };
            case PlanError::InvalidCollectionMutation: {
                return engine::invalid(result.context);
            }
            case PlanError::InvalidSubscriptTarget: {
                return engine::invalid(result.context);
            }
            case PlanError::UnsetSubscriptValue: {
                return engine::invalid(AutoString8("Invalid unset value for argument in call to subscript on ") + result.context);
            }
            case PlanError::UnsetValueInWhere:
                return engine::Failure{
                    .kind    = engine::FailureKind::Invalid,
                    .message = AutoString8("Invalid unset value in where clause"),
                };
            case PlanError::Invalid:
                return engine::invalid(result.context);
            case PlanError::InvalidTtlArgument:
            case PlanError::InvalidWritetimeArgument: {
                return engine::invalid(result.context);
            }
        }
        return {};
    }
}
