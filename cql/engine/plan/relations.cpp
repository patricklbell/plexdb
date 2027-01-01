module cql.engine.plan.relations;

import plexdb.dynamic.tagged_union;
import plexdb.tagged_union;

import cql.engine.plan.values;
import cql.engine.storage.key;
import cql.language.column_value;

namespace cql::planner {
    using ColumnRelation    = WhereClause::ColumnExpressionRelation;
    using TupleRelation     = WhereClause::TupleExpressionRelation;
    using TokenRelation     = WhereClause::TokenRelation;
    using SubscriptRelation = WhereClause::SubscriptedRelation;

    using TuplesResult = Expected<ValueTuples, AutoString8>;

    static Unexpected<AutoString8> fail(AutoString8 message) {
        return Unexpected<AutoString8>{move(message)};
    }

    static Unexpected<AutoString8> unset_value() {
        return fail("Invalid unset value in where clause"_as);
    }

    // ========================================================================
    // values
    // ========================================================================
    static Expected<ColumnValue, AutoString8> compared_value(const Term& term, const Compared& compared, const EvalContext& ctx) {
        Evaluated evaluated = evaluate(term, ctx);
        if (is_unset(evaluated)) {
            return unset_value();
        }
        auto value = resolve_value(evaluated, compared.name, compared.type, ctx);
        if (!value || compared.col == nullptr) {
            return value;
        }
        if (type::is_counter(compared.type) && type_matches_tag<Null>(*value)) {
            return fail("Invalid null value for counter increment/decrement"_as);
        }
        if (compared.col->key_kind != schema::KeyKind::None) {
            if (Optional<AutoString8> error = key_value_error(*compared.col, *value)) {
                return fail(move(*error));
            }
        }
        return value;
    }

    static Optional<AutoString8> add_tuple(ValueTuples& out, TArrayView<const Term> terms, const PlannedRelation& r, const EvalContext& ctx) {
        if (terms.length != r.compared.length) {
            return "Expected "_as + to_str(r.compared.length) + " elements in value tuple, but got " + to_str(terms.length);
        }
        ValueTuple tuple;
        reserve(tuple, terms.length);
        for (U64 i = 0; i < terms.length; i++) {
            auto value = compared_value(terms[i], r.compared[i], ctx);
            if (!value) {
                return move(value.error());
            }
            push_back(tuple, move(*value));
        }
        push_back(out, move(tuple));
        return {};
    }

    // the elements of a list as the query writes it, or of one bound to a marker
    static const DynamicArray<Term>* elements_of(const Term& list) {
        if (type_matches_tag<TupleLiteral>(list.value)) {
            return &get<TupleLiteral>(list.value).elements;
        }
        return type_matches_tag<ListOrVectorLiteral>(list.value) ? &get<ListOrVectorLiteral>(list.value).elements : nullptr;
    }

    static TuplesResult listed_values(const Term& list, const PlannedRelation& r, const EvalContext& ctx) {
        const Term& bound = bound_term(list, ctx);
        ValueTuples tuples;
        if (const DynamicArray<Term>* elements = elements_of(bound)) {
            reserve(tuples, elements->length);
            for (const Term& element : *elements) {
                // @note a null in an IN list matches nothing
                if (is_null(evaluate(element, ctx))) {
                    continue;
                }
                if (Optional<AutoString8> error = add_tuple(tuples, {&element, 1}, r, ctx)) {
                    return fail(move(*error));
                }
            }
        } else if (is_unset(evaluate(bound, ctx))) {
            return unset_value();
        }
        return tuples;
    }

    static Optional<AutoString8> add_written_tuple(ValueTuples& out, const Term& term, const PlannedRelation& r, const EvalContext& ctx) {
        const Term& bound = bound_term(term, ctx);
        if (type_matches_tag<TupleLiteral>(bound.value)) {
            return add_tuple(out, get<TupleLiteral>(bound.value).elements, r, ctx);
        }
        if (is_unset(evaluate(bound, ctx))) {
            return unset_value().error;
        }
        return add_tuple(out, {&bound, 1}, r, ctx);
    }

    static TuplesResult tuple_values(const TupleRelation& written, const PlannedRelation& r, const EvalContext& ctx) {
        ValueTuples           tuples;
        Optional<AutoString8> error;
        if (r.op != Operator::in) {
            // @note `(a, b) = (1, 2)` parses as two values, `(a, b) = ?` as one
            bool one_tuple = written.values.length == 1 && r.compared.length > 1;
            error          = one_tuple ? add_written_tuple(tuples, written.values[0], r, ctx) : add_tuple(tuples, written.values, r, ctx);
            return error ? TuplesResult{fail(move(*error))} : TuplesResult{move(tuples)};
        }
        const DynamicArray<Term>* listed = &written.values;
        if (written.values_bound_as_list) {
            const Term& list = bound_term(written.values[0], ctx);
            if (is_unset(evaluate(list, ctx))) {
                return unset_value();
            }
            listed = elements_of(list);
        }
        for (U64 i = 0; listed != nullptr && i < listed->length && !error; i++) {
            error = add_written_tuple(tuples, (*listed)[i], r, ctx);
        }
        return error ? TuplesResult{fail(move(*error))} : TuplesResult{move(tuples)};
    }

    static TuplesResult token_values(const TokenRelation& written, const PlannedRelation& r, const schema::Table& tbl, EvalContext ctx) {
        ctx.table = &tbl;
        ValueTuples tuples;
        if (Optional<AutoString8> error = add_tuple(tuples, {&written.value, 1}, r, ctx)) {
            return fail(move(*error));
        }
        return tuples;
    }

    static TuplesResult relation_values(const PlannedRelation& r, const schema::Table& tbl, const EvalContext& ctx) {
        return visit(r.relation->value, [&]<typename T>(const T& written) -> TuplesResult {
            if constexpr (SameAs<T, TupleRelation>) {
                return tuple_values(written, r, ctx);
            } else if constexpr (SameAs<T, TokenRelation>) {
                return token_values(written, r, tbl, ctx);
            } else if constexpr (SameAs<T, SubscriptRelation>) {
                const Term* terms[] = {&written.subscript, &written.value};
                ValueTuple  tuple;
                for (const Term* term : terms) {
                    auto value = compared_value(*term, r.compared[tuple.length], ctx);
                    if (!value) {
                        return fail(move(value.error()));
                    }
                    push_back(tuple, move(*value));
                }
                ValueTuples tuples;
                push_back(tuples, move(tuple));
                return tuples;
            } else {
                if (r.op == Operator::in) {
                    return listed_values(written.value, r, ctx);
                }
                ValueTuples tuples;
                if (Optional<AutoString8> error = add_tuple(tuples, {&written.value, 1}, r, ctx)) {
                    return fail(move(*error));
                }
                return tuples;
            }
        });
    }

    // ========================================================================
    // planning
    // ========================================================================
    static Compared whole_column(const schema::Column& col) {
        return Compared{.name = col.name, .type = col.type, .col = &col};
    }

    static PlannedRelation describe_relation(const WhereClause::Relation& relation, const schema::Table& tbl) {
        PlannedRelation out{.relation = &relation, .op = Operator::eq, .columns = {}, .compared = {}, .constant = {}};
        visit(relation.value, [&]<typename T>(const T& r) {
            out.op = r.operator_;
            if constexpr (SameAs<T, TupleRelation> || SameAs<T, TokenRelation>) {
                for (const ColumnName& name : r.columns) {
                    push_back(out.columns, *schema::find_column(tbl, name.identifier));
                }
            } else {
                push_back(out.columns, *schema::find_column(tbl, r.column.identifier));
            }
            const schema::Column& col = tbl.cols[out.columns[0]];
            if constexpr (SameAs<T, TokenRelation>) {
                push_back(out.compared, Compared{.name = "partition key token"_as, .type = type::create_basic(type::Basic::bigint)});
            } else if constexpr (SameAs<T, SubscriptRelation>) {
                push_back(out.compared, Compared{.name = "key("_as + col.name + ")", .type = *type::contained_type(col.type, true)});
                push_back(out.compared, Compared{.name = "value("_as + col.name + ")", .type = *type::contained_type(col.type, false)});
            } else if (out.op == Operator::contains || out.op == Operator::contains_key) {
                push_back(out.compared, Compared{.name = col.name, .type = *type::contained_type(col.type, out.op == Operator::contains_key)});
            } else {
                for (U64 ci : out.columns) {
                    push_back(out.compared, whole_column(tbl.cols[ci]));
                }
            }
        });
        return out;
    }

    static bool has_constant_values(const WhereClause::Relation& relation) {
        return visit(relation.value, []<typename T>(const T& r) {
            if constexpr (SameAs<T, TupleRelation>) {
                for (const Term& value : r.values) {
                    if (!is_constant(value)) {
                        return false;
                    }
                }
                return true;
            } else if constexpr (SameAs<T, SubscriptRelation>) {
                return is_constant(r.subscript) && is_constant(r.value);
            } else {
                return is_constant(r.value);
            }
        });
    }

    Expected<DynamicArray<PlannedRelation>, AutoString8> plan_relations(const WhereClause& where, const schema::Table& tbl) {
        DynamicArray<PlannedRelation> planned;
        reserve(planned, where.relations.length);
        for (const WhereClause::Relation& relation : where.relations) {
            PlannedRelation& r = push_back(planned, describe_relation(relation, tbl));
            if (!has_constant_values(relation)) {
                continue;
            }
            auto values = relation_values(r, tbl, EvalContext{});
            if (!values) {
                return fail(move(values.error()));
            }
            r.constant = move(*values);
        }
        return planned;
    }

    // ========================================================================
    // binding
    // ========================================================================
    Expected<DynamicArray<ValueTuples>, AutoString8> bind_relations(
        const DynamicArray<PlannedRelation>& relations, const schema::Table& tbl, const EvalContext& ctx
    ) {
        DynamicArray<ValueTuples> bound;
        reserve(bound, relations.length);
        U64 combinations = 1;
        for (const PlannedRelation& r : relations) {
            auto values = r.constant ? TuplesResult{*r.constant} : relation_values(r, tbl, ctx);
            if (!values) {
                return fail(move(values.error()));
            }
            // @note every combination of the values of a primary key's IN lists is looked up
            if (r.op == Operator::in && tbl.cols[r.columns[0]].key_kind != schema::KeyKind::None) {
                combinations *= max(values->length, U64(1));
            }
            if (combinations > MAX_IN_COMBINATIONS) {
                return fail("The IN restrictions on the primary key select more than "_as + to_str(MAX_IN_COMBINATIONS) + " combinations of values");
            }
            push_back(bound, move(*values));
        }
        return bound;
    }

    // ========================================================================
    // filtering
    // ========================================================================
    static bool satisfies(S32 order, Operator op) {
        switch (op) {
            case Operator::eq:
            case Operator::in:
                return order == 0;
            case Operator::lt:
                return order < 0;
            case Operator::le:
                return order <= 0;
            case Operator::gt:
                return order > 0;
            case Operator::ge:
                return order >= 0;
            default:
                break;
        }
        assert_true(false, "operator does not compare two values");
        return false;
    }

    static bool is_absent(const ColumnValue& value) {
        return type_matches_tag<Null>(value);
    }

    static bool passes_value(const ColumnValue& value, const ColumnValue& other, const type::Type& type, Operator op) {
        return !is_absent(value) && !is_absent(other) && satisfies(compare_typed_values(value, other, type), op);
    }

    // compares column by column, and is false when it reaches a null before the columns differ
    static bool passes_tuple(const PlannedRelation& r, const ValueTuple& tuple, TArrayView<const ColumnValue> row) {
        S32 order = 0;
        for (U64 i = 0; i < tuple.length && order == 0; i++) {
            const ColumnValue& value = row[r.columns[i]];
            if (is_absent(value) || is_absent(tuple[i])) {
                return false;
            }
            order = compare_typed_values(value, tuple[i], r.compared[i].type);
        }
        return satisfies(order, r.op);
    }

    static bool passes_entry(const ColumnValue& map, const PlannedRelation& r, const ValueTuple& entry) {
        using Map = DynamicTaggedMap<NestedColumnValue, NestedColumnValue>;
        if (is_absent(map)) {
            return false;
        }
        for (const auto& stored : get<Map>(map)) {
            if (passes_value(stored.first.value, entry[0], r.compared[0].type, Operator::eq)) {
                return passes_value(stored.second.value, entry[1], r.compared[1].type, r.op);
            }
        }
        return false;
    }

    bool passes(const PlannedRelation& r, const ValueTuples& values, const schema::Table& tbl, TArrayView<const ColumnValue> row) {
        if (type_matches_tag<TokenRelation>(r.relation->value)) {
            return passes_value(ColumnValue{key::compute_partition_token(tbl, {row.ptr, row.length})}, values[0][0], r.compared[0].type, r.op);
        }
        if (type_matches_tag<SubscriptRelation>(r.relation->value)) {
            return passes_entry(row[r.columns[0]], r, values[0]);
        }
        if (r.op == Operator::contains || r.op == Operator::contains_key) {
            return contains_element(row[r.columns[0]], values[0][0], r.compared[0].type, r.op == Operator::contains_key);
        }
        for (const ValueTuple& tuple : values) {
            if (passes_tuple(r, tuple, row)) {
                return true;
            }
        }
        return false;
    }
}
