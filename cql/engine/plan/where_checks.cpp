module cql.engine.plan.where_checks;

import plexdb.dynamic.tagged_union;
import plexdb.expected;
import plexdb.tagged_union;

import cql.column_types;
import cql.engine.execute.evaluator;
import cql.engine.plan.values;
import cql.language.term_text;
import cql.language.types;

using namespace cql::column_types;

namespace cql::planner {
    using ColumnRelation    = WhereClause::ColumnExpressionRelation;
    using TupleRelation     = WhereClause::TupleExpressionRelation;
    using TokenRelation     = WhereClause::TokenRelation;
    using SubscriptRelation = WhereClause::SubscriptedRelation;

    Optional<U64> key_position(const schema::Table& tbl, const DynamicArray<U64>& key, String8 name) {
        for (U64 position = 0; position < key.length; position++) {
            if (tbl.cols[key[position]].name == name) {
                return position;
            }
        }
        return {};
    }

    static AutoString8 undefined_column(const ColumnName& name) {
        return "Undefined column name "_as + name.identifier;
    }

    // ========================================================================
    // contradictory restrictions
    // ========================================================================
    struct ColumnRestrictions {
        bool equality = false;
        bool start    = false;
        bool end      = false;
    };

    static Optional<AutoString8> add_restriction(ColumnRestrictions& seen, Operator op, String8 name) {
        bool is_equality = op == Operator::eq || op == Operator::in;
        bool is_start    = op == Operator::gt || op == Operator::ge;
        bool is_end      = op == Operator::lt || op == Operator::le;
        if ((is_equality && (seen.start || seen.end)) || ((is_start || is_end) && seen.equality)) {
            return "Column \""_as + name + "\" cannot be restricted by both an equality and an inequality relation";
        }
        if (is_equality && seen.equality) {
            return AutoString8(name) + " cannot be restricted by more than one relation if it includes an Equal";
        }
        if ((is_start && seen.start) || (is_end && seen.end)) {
            return "More than one restriction was found for the "_as + (is_start ? "start" : "end") + " bound on " + name;
        }
        seen.equality |= is_equality;
        seen.start |= is_start;
        seen.end |= is_end;
        return {};
    }

    static Optional<AutoString8> contradiction_error(const WhereClause& where, const schema::Table& tbl) {
        DynamicArray<ColumnRestrictions> seen;
        resize(seen, tbl.cols.length);
        for (const auto& relation : where.relations) {
            DynamicArray<ColumnName> names;
            Operator                 op = Operator::eq;
            if (type_matches_tag<ColumnRelation>(relation.value)) {
                op = get<ColumnRelation>(relation.value).operator_;
                push_back(names, get<ColumnRelation>(relation.value).column);
            } else if (type_matches_tag<TupleRelation>(relation.value)) {
                op    = get<TupleRelation>(relation.value).operator_;
                names = get<TupleRelation>(relation.value).columns;
                // @note a slice bounds the first of its columns
                resize(names, is_inequality(op) ? 1_u64 : names.length);
            }
            for (const ColumnName& name : names) {
                U64 ci = *schema::find_column(tbl, name.identifier);
                if (auto error = add_restriction(seen[ci], op, tbl.cols[ci].name)) {
                    return error;
                }
            }
        }
        // a slice of several columns follows equalities on every clustering column before them
        for (const auto& relation : where.relations) {
            if (!type_matches_tag<TupleRelation>(relation.value) || !is_inequality(get<TupleRelation>(relation.value).operator_)) {
                continue;
            }
            U64 first = *key_position(tbl, tbl.clustering_key_col_indices, get<TupleRelation>(relation.value).columns[0].identifier);
            for (U64 i = 0; i < first; i++) {
                if (!seen[tbl.clustering_key_col_indices[i]].equality) {
                    return "Multi-column slice restrictions cannot be used for filtering."_as;
                }
            }
        }
        return {};
    }

    // ========================================================================
    // single relations
    // ========================================================================
    static Optional<AutoString8> operator_error(Operator op, const schema::Column& col) {
        switch (op) {
            case Operator::is_not:
                return AutoString8(col.name) + " IS NOT NULL is only supported in materialized view creation";
            case Operator::like:
                return "LIKE restriction is only supported on properly indexed columns. "_as + col.name + " LIKE ? is not valid.";
            case Operator::contains_key:
                return type::contained_type(col.type, true) ? Optional<AutoString8>{} : "Cannot use CONTAINS KEY on non-map column "_as + col.name;
            case Operator::contains:
                return type::contained_type(col.type, false) ? Optional<AutoString8>{} : "Cannot use CONTAINS on non-collection column "_as + col.name;
            default:
                break;
        }
        if (type::is_collection(col.type) && type::is_multi_cell(col.type)) {
            return "Collection column '"_as + col.name + "' (" + to_str(col.type) + ") cannot be restricted by a '" + operator_text(op) + "' relation";
        }
        return {};
    }

    static bool compares_values(Operator op) {
        return op == Operator::eq || op == Operator::in || is_inequality(op);
    }

    static AutoString8 joined_names(const DynamicArray<ColumnName>& columns) {
        DynamicArray<AutoString8> names;
        for (const ColumnName& column : columns) {
            push_back(names, column.identifier);
        }
        return join(names, ", ");
    }

    static AutoString8 inequality_unsupported(AutoString8 left, const Term& right) {
        return "Unsupported \"!=\" relation: "_as + left + " != " + term_text(right);
    }

    static Optional<AutoString8> relation_error(const ColumnRelation& r, const schema::Table& tbl) {
        const schema::Column& col = tbl.cols[*schema::find_column(tbl, r.column.identifier)];
        return r.operator_ == Operator::ne ? Optional<AutoString8>{inequality_unsupported(col.name, r.value)} : operator_error(r.operator_, col);
    }

    static Optional<AutoString8> relation_error(const TupleRelation& r, const schema::Table& tbl) {
        Optional<U64> previous;
        for (const ColumnName& column : r.columns) {
            U64 position = *key_position(tbl, tbl.clustering_key_col_indices, column.identifier);
            if (previous && position != *previous + 1) {
                return "Clustering columns must appear in the PRIMARY KEY order in multi-column relations"_as;
            }
            previous = position;
        }
        if (r.operator_ == Operator::ne) {
            return inequality_unsupported("("_as + joined_names(r.columns) + ")", r.values.length == 1 ? r.values[0] : Term{.value = TupleLiteral{.elements = r.values}});
        }
        return compares_values(r.operator_) ? Optional<AutoString8>{} : AutoString8(operator_text(r.operator_)) + " cannot be used for Multi-column relations";
    }

    // the right side of a token relation: a bigint, or token(...) of a value for each partition
    // key column
    static Optional<AutoString8> token_value_error(const Term& value, const schema::Table& tbl) {
        const DynamicArray<U64>& key = tbl.partition_key_col_indices;
        if (!type_matches_tag<FunctionCall>(value.value) || get<FunctionCall>(value.value).identifier != "token") {
            return {};
        }
        const DynamicArray<Term>& arguments = get<FunctionCall>(value.value).arguments;
        if (arguments.length != key.length) {
            return "Invalid number of arguments in call to function system.token: "_as + to_str(key.length) + " required but " + to_str(arguments.length) + " provided";
        }
        for (U64 i = 0; i < key.length; i++) {
            const type::Type& type = tbl.cols[key[i]].type;
            if (is_constant(arguments[i]) && !plan_value(arguments[i], "token"_as, type)) {
                return "Type error: "_as + term_text(arguments[i]) + " cannot be passed as argument " + to_str(i) + " of function system.token of type " + to_str(type);
            }
        }
        return {};
    }

    // token(...) names every partition key column, in order
    static Optional<AutoString8> relation_error(const TokenRelation& r, const schema::Table& tbl) {
        const DynamicArray<U64>& key      = tbl.partition_key_col_indices;
        bool                     in_order = r.columns.length == key.length;
        for (U64 i = 0; i < r.columns.length; i++) {
            Optional<U64> position = key_position(tbl, key, r.columns[i].identifier);
            if (!position) {
                return "The token() function is only supported on the partition key, found on "_as + r.columns[i].identifier;
            }
            in_order = in_order && *position == i;
        }
        if (in_order) {
            return r.operator_ == Operator::ne ? Optional<AutoString8>{inequality_unsupported("token()"_as, r.value)} : token_value_error(r.value, tbl);
        }
        if (r.columns.length != key.length) {
            return "The token() function must be applied to all partition key components or none of them"_as;
        }
        AutoString8 names{""};
        for (U64 i = 0; i < key.length; i++) {
            names = names + (i > 0 ? ", " : "") + tbl.cols[key[i]].name;
        }
        return "The token function arguments must be in the partition key order: "_as + names;
    }

    static Optional<AutoString8> relation_error(const SubscriptRelation& r, const schema::Table& tbl) {
        const schema::Column& col = tbl.cols[*schema::find_column(tbl, r.column.identifier)];
        if (type_matches_tag<type::List>(col.type.value)) {
            return "Indexes on list entries (l[index] = value) are not currently supported."_as;
        }
        if (!type_matches_tag<type::Map>(col.type.value)) {
            return "Column "_as + col.name + " cannot be used as a map";
        }
        if (r.operator_ == Operator::ne) {
            return inequality_unsupported(AutoString8(col.name) + "[" + term_text(r.subscript) + "]", r.value);
        }
        if (get<type::Map>(col.type.value).frozen) {
            return "Map-entry equality predicates on frozen map column "_as + col.name + " are not supported";
        }
        return compares_values(r.operator_) ? Optional<AutoString8>{} : AutoString8(operator_text(r.operator_)) + " cannot be used for map entries";
    }

    static Optional<AutoString8> unknown_column_error(const WhereClause::Relation& relation, const schema::Table& tbl) {
        return visit(relation.value, [&](const auto& r) -> Optional<AutoString8> {
            using T = RemoveCVRef<decltype(r)>;
            if constexpr (SameAs<T, TupleRelation> || SameAs<T, TokenRelation>) {
                for (const ColumnName& column : r.columns) {
                    Optional<U64> ci = schema::find_column(tbl, column.identifier);
                    if (!ci) {
                        return undefined_column(column);
                    }
                    if (SameAs<T, TupleRelation> && tbl.cols[*ci].key_kind != schema::KeyKind::ClusteringKey) {
                        return "Multi-column relations can only be applied to clustering columns but was applied to: "_as + tbl.cols[*ci].name;
                    }
                }
                return {};
            } else {
                return schema::find_column(tbl, r.column.identifier) ? Optional<AutoString8>{} : undefined_column(r.column);
            }
        });
    }

    static Optional<AutoString8> where_error(const WhereClause& where, const schema::Table& tbl) {
        for (const auto& relation : where.relations) {
            if (auto error = unknown_column_error(relation, tbl)) {
                return error;
            }
        }
        if (auto error = contradiction_error(where, tbl)) {
            return error;
        }
        for (const auto& relation : where.relations) {
            Optional<AutoString8> error = visit(relation.value, [&](const auto& r) {
                return relation_error(r, tbl);
            });
            if (error) {
                return error;
            }
        }
        return {};
    }

    // ========================================================================
    // statements
    // ========================================================================
    // SELECT DISTINCT reads whole partitions, so WHERE restricts only the partition key and static
    // columns
    static bool restricts_whole_partitions(const WhereClause& where, const schema::Table& tbl) {
        for (const auto& relation : where.relations) {
            if (type_matches_tag<TupleRelation>(relation.value)) {
                return false;
            }
            if (type_matches_tag<ColumnRelation>(relation.value)) {
                const schema::Column& col = tbl.cols[*schema::find_column(tbl, get<ColumnRelation>(relation.value).column.identifier)];
                if (col.key_kind != schema::KeyKind::PartitionKey && !col.is_static) {
                    return false;
                }
            }
        }
        return true;
    }

    Optional<AutoString8> select_where_error(const Select& stmt, const schema::Table& tbl) {
        if (!stmt.where) {
            return {};
        }
        if (auto error = where_error(*stmt.where, tbl)) {
            return error;
        }
        for (const auto& relation : stmt.where->relations) {
            if (!type_matches_tag<ColumnRelation>(relation.value)) {
                continue;
            }
            const auto&           r   = get<ColumnRelation>(relation.value);
            const schema::Column& col = tbl.cols[*schema::find_column(tbl, r.column.identifier)];
            // @note durations have no order, inside a collection, tuple or user type as well
            if (is_inequality(r.operator_) && type::contains_duration(col.type)) {
                return "Slice restrictions are not supported on duration columns"_as;
            }
        }
        if (stmt.distinct && !restricts_whole_partitions(*stmt.where, tbl)) {
            return "SELECT DISTINCT with WHERE clause only supports restriction by partition key and/or static columns."_as;
        }
        return {};
    }

    Optional<AutoString8> mutation_where_error(const WhereClause& where, const schema::Table& tbl) {
        if (auto error = where_error(where, tbl)) {
            return error;
        }
        for (const auto& relation : where.relations) {
            if (type_matches_tag<TokenRelation>(relation.value)) {
                return "The token function cannot be used in WHERE clauses for UPDATE"_as;
            }
            if (type_matches_tag<SubscriptRelation>(relation.value)) {
                return "Non PRIMARY KEY columns found in where clause: "_as + get<SubscriptRelation>(relation.value).column.identifier;
            }
            if (!type_matches_tag<ColumnRelation>(relation.value)) {
                continue;
            }
            const auto&           r   = get<ColumnRelation>(relation.value);
            const schema::Column& col = tbl.cols[*schema::find_column(tbl, r.column.identifier)];
            switch (col.key_kind) {
                case schema::KeyKind::None:
                    return "Non PRIMARY KEY columns found in where clause: "_as + r.column.identifier;
                case schema::KeyKind::ClusteringKey:
                    if (r.operator_ == Operator::contains || r.operator_ == Operator::contains_key) {
                        return "Cannot restrict clustering column "_as + r.column.identifier + " by a " + operator_text(r.operator_) + " relation in a modification statement";
                    }
                    break;
                case schema::KeyKind::PartitionKey:
                    if (r.operator_ != Operator::eq && r.operator_ != Operator::in) {
                        return "Only EQ and IN relation are supported on the partition key (unless you use the token() function)"_as;
                    }
                    break;
            }
        }
        return {};
    }
}
