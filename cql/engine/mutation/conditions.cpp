module cql.engine.mutation.conditions;

import plexdb.dynamic.tagged_union;

import cql.engine.storage.io;
import cql.language.column_value;

namespace cql::engine {
    using List = DynamicArray<NestedColumnValue>;
    using Set  = DynamicSet<NestedColumnValue>;
    using Map  = DynamicMap<NestedColumnValue, NestedColumnValue>;

    static Unexpected<Failure> fail(AutoString8 message) {
        return Unexpected<Failure>{invalid(move(message))};
    }

    static Unexpected<Failure> fail_syntax(AutoString8 message) {
        return Unexpected<Failure>{
            Failure{.kind = FailureKind::SyntaxError, .message = move(message)}
        };
    }

    // ========================================================================
    // resolving
    // ========================================================================
    // @note null fields of a tuple or user type are allowed
    static bool has_null_element(const ColumnValue& value, const type::Type& type) {
        const NestedColumnValue null{ColumnValue{Null{}}};
        if (type_matches_tag<type::List>(type.value) && type_matches_tag<List>(value)) {
            return contains(get<List>(value), null);
        }
        if (type_matches_tag<Set>(value)) {
            return contains(get<Set>(value), null);
        }
        if (type_matches_tag<Map>(value)) {
            for (const auto& entry : get<Map>(value)) {
                if (entry.first == null || entry.second == null) {
                    return true;
                }
            }
        }
        return false;
    }

    static Expected<ColumnValue, Failure> resolve_compared_value(
        const Evaluated& value, const ResolvedCondition& condition, const schema::Column& col, const EvalContext& ctx
    ) {
        if (is_unset(value)) {
            return fail("Invalid 'unset' value in condition"_as);
        }
        Optional<ColumnValue> resolved = io::resolve_evaluated(value, condition.type, ctx);
        if (!resolved) {
            return fail("Invalid value for column "_as + col.name + " in condition");
        }
        if (has_null_element(*resolved, condition.type)) {
            return fail("null is not supported inside collections"_as);
        }
        bool whole   = type_matches_tag<ResolvedCondition::WholeColumn>(condition.part);
        bool is_null = type_matches_tag<Null>(*resolved) || (whole && is_stored_as_null(*resolved, condition.type));
        if (!is_null) {
            return move(*resolved);
        }
        if (condition.op != Operator::eq && condition.op != Operator::ne && condition.op != Operator::in) {
            return fail("Invalid comparison with null for operator \""_as + operator_text(condition.op) + "\"");
        }
        return ColumnValue{Null{}};
    }

    static Expected<DynamicArray<Evaluated>, Failure> in_condition_values(
        const Term& list, const schema::Column& col, const EvalContext& ctx
    ) {
        Evaluated evaluated = evaluate(list, ctx);
        if (is_unset(evaluated)) {
            return fail("Invalid 'unset' value in condition"_as);
        }
        if (is_null(evaluated)) {
            return fail("Invalid null list in IN condition"_as);
        }
        DynamicArray<Evaluated> values;
        if (type_matches_tag<TupleLiteral>(evaluated.value) || type_matches_tag<ListOrVectorLiteral>(evaluated.value)) {
            const DynamicArray<Term>& elements = type_matches_tag<TupleLiteral>(evaluated.value) ? get<TupleLiteral>(evaluated.value).elements : get<ListOrVectorLiteral>(evaluated.value).elements;
            for (const Term& element : elements) {
                push_back(values, evaluate(element, ctx));
            }
            return values;
        }
        if (type_matches_tag<ColumnValue>(evaluated.value) && type_matches_tag<List>(get<ColumnValue>(evaluated.value))) {
            for (const NestedColumnValue& element : get<List>(get<ColumnValue>(evaluated.value))) {
                push_back(values, Evaluated{element.value});
            }
            return values;
        }
        return fail("Invalid IN condition on column "_as + col.name);
    }

    static Optional<Failure> resolve_field(ResolvedCondition& condition, String8 field, const schema::Column& col) {
        if (!type_matches_tag<type::UdtRef>(col.type.value)) {
            return invalid("Invalid field selection: "_as + col.name + " is not a user type");
        }
        const type::UDT& udt = *get<type::UdtRef>(col.type.value).udt;
        for (U64 i = 0; i < udt.field_names.length; i++) {
            if (udt.field_names[i] == field) {
                condition.part = ResolvedCondition::Field{i};
                condition.type = udt.field_types[i];
                return {};
            }
        }
        return invalid("Unknown field "_as + field + " in user type " + udt.name);
    }

    static Optional<Failure> resolve_element(
        ResolvedCondition& condition, const Term& index, const schema::Column& col, const EvalContext& ctx
    ) {
        bool is_list = type_matches_tag<type::List>(col.type.value);
        if (!is_list && !type_matches_tag<type::Map>(col.type.value)) {
            return invalid("Invalid element access syntax for non-collection column "_as + col.name);
        }
        Evaluated key = evaluate(index, ctx);
        if (is_unset(key)) {
            return invalid("Invalid 'unset' value in condition"_as);
        }
        if (is_null(key)) {
            return invalid("Invalid null value for "_as + (is_list ? "list index" : "map key"));
        }
        type::Type            key_type = is_list ? type::create_basic(type::Basic::int_) : *type::contained_type(col.type, true);
        Optional<ColumnValue> resolved = io::resolve_evaluated(key, key_type, ctx);
        if (!resolved) {
            return invalid("Invalid element key for column "_as + col.name);
        }
        condition.part = ResolvedCondition::Element{.key = move(*resolved), .key_type = move(key_type)};
        condition.type = *type::contained_type(col.type, false);
        return {};
    }

    static Optional<Failure> resolve_contains(ResolvedCondition& condition, const schema::Column& col) {
        bool keys = condition.op == Operator::contains_key;
        if (!type_matches_tag<ResolvedCondition::WholeColumn>(condition.part)) {
            return Failure{.kind = FailureKind::SyntaxError, .message = "CONTAINS cannot apply to an element of "_as + col.name};
        }
        if (keys && !type_matches_tag<type::Map>(col.type.value)) {
            return invalid("Cannot use CONTAINS KEY on non-map column "_as + col.name);
        }
        if (!type::is_collection(col.type)) {
            return invalid("Cannot use CONTAINS on non-collection column "_as + col.name);
        }
        condition.type = *type::contained_type(col.type, keys);
        return {};
    }

    static Expected<ResolvedCondition, Failure> resolve_condition(const schema::Table& tbl, const Condition& cond, const EvalContext& ctx) {
        Optional<U64> ci = schema::find_column(tbl, cond.selection.column.identifier);
        if (!ci) {
            return fail("Undefined column name "_as + cond.selection.column.identifier);
        }
        const schema::Column& col = tbl.cols[*ci];
        if (col.key_kind != schema::KeyKind::None) {
            return fail("PRIMARY KEY column '"_as + col.name + "' cannot have IF conditions");
        }
        if (cond.op == Operator::is_not || cond.op == Operator::like) {
            return fail_syntax(AutoString8(operator_text(cond.op)) + " is not supported in conditions");
        }

        ResolvedCondition condition{.col_idx = *ci, .op = cond.op, .part = ResolvedCondition::WholeColumn{}, .type = col.type, .values = {}};
        Optional<Failure> failure;
        if (cond.selection.access && type_matches_tag<SimpleSelection::FieldAccess>(*cond.selection.access)) {
            failure = resolve_field(condition, get<SimpleSelection::FieldAccess>(*cond.selection.access).field, col);
        } else if (cond.selection.access) {
            failure = resolve_element(condition, get<SimpleSelection::Subscript>(*cond.selection.access).index, col, ctx);
        }
        if (!failure && (cond.op == Operator::contains || cond.op == Operator::contains_key)) {
            failure = resolve_contains(condition, col);
        }
        if (failure) {
            return Unexpected<Failure>{move(*failure)};
        }
        if (is_inequality(cond.op) && type::contains_duration(condition.type)) {
            return fail("Slice conditions ( "_as + operator_text(cond.op) + " ) are not supported on durations");
        }

        DynamicArray<Evaluated> values;
        if (cond.op == Operator::in) {
            auto listed = in_condition_values(cond.value, col, ctx);
            if (!listed) {
                return Unexpected<Failure>{move(listed.error())};
            }
            values = move(*listed);
        } else {
            push_back(values, evaluate(cond.value, ctx));
        }
        for (const Evaluated& value : values) {
            auto resolved = resolve_compared_value(value, condition, col, ctx);
            if (!resolved) {
                return Unexpected<Failure>{move(resolved.error())};
            }
            push_back(condition.values, move(*resolved));
        }
        return condition;
    }

    Expected<RowCheck, Failure> resolve_check(const IfClause& clause, const schema::Table& tbl, const EvalContext& ctx) {
        if (type_matches_tag<IfExists>(clause)) {
            return RowCheck{IfRowExists{}};
        }
        IfAllHold conditions;
        for (const Condition& condition : get<IfConditions>(clause).conditions) {
            auto resolved = resolve_condition(tbl, condition, ctx);
            if (!resolved) {
                return Unexpected<Failure>{move(resolved.error())};
            }
            push_back(conditions, move(*resolved));
        }
        return RowCheck{move(conditions)};
    }

    // ========================================================================
    // checking
    // ========================================================================
    static bool values_equal(const ColumnValue& a, const ColumnValue& b, const type::Type& type) {
        bool a_null = type_matches_tag<Null>(a);
        bool b_null = type_matches_tag<Null>(b);
        if (a_null || b_null) {
            return a_null == b_null;
        }
        // @note a duration has equality but no order
        return type::contains_duration(type) ? NestedColumnValue{a} == NestedColumnValue{b} : compare_typed_values(a, b, type) == 0;
    }

    // Null when the column holds no such part
    static ColumnValue compared_part(const ResolvedCondition& condition, const ColumnValue& column_value) {
        return visit(condition.part, [&](const auto& part) -> ColumnValue {
            using P = RemoveCVRef<decltype(part)>;
            if constexpr (SameAs<P, ResolvedCondition::WholeColumn>) {
                return column_value;
            } else if constexpr (SameAs<P, ResolvedCondition::Field>) {
                bool present = type_matches_tag<List>(column_value) && part.position < get<List>(column_value).length;
                return present ? get<List>(column_value)[part.position].value : ColumnValue{Null{}};
            } else {
                if (type_matches_tag<List>(column_value)) {
                    const List& list  = get<List>(column_value);
                    S32         index = get<S32>(part.key);
                    return index >= 0 && U64(index) < list.length ? list[U64(index)].value : ColumnValue{Null{}};
                }
                if (type_matches_tag<Map>(column_value)) {
                    for (const auto& entry : get<Map>(column_value)) {
                        if (values_equal(entry.first.value, part.key, part.key_type)) {
                            return entry.second.value;
                        }
                    }
                }
                return ColumnValue{Null{}};
            }
        });
    }

    static bool contains_value(const ColumnValue& collection, const ColumnValue& value, bool keys, const type::Type& type) {
        if (type_matches_tag<List>(collection)) {
            for (const NestedColumnValue& element : get<List>(collection)) {
                if (values_equal(element.value, value, type)) {
                    return true;
                }
            }
        } else if (type_matches_tag<Set>(collection)) {
            for (const NestedColumnValue& element : get<Set>(collection)) {
                if (values_equal(element.value, value, type)) {
                    return true;
                }
            }
        } else if (type_matches_tag<Map>(collection)) {
            for (const auto& entry : get<Map>(collection)) {
                if (values_equal(keys ? entry.first.value : entry.second.value, value, type)) {
                    return true;
                }
            }
        }
        return false;
    }

    bool condition_holds(const ResolvedCondition& condition, const ColumnValue& column_value) {
        const ColumnValue current = compared_part(condition, column_value);
        const type::Type& type    = condition.type;
        auto              order   = [&] {
            return compare_typed_values(current, condition.values[0], type);
        };
        bool present = !type_matches_tag<Null>(current);
        switch (condition.op) {
            case Operator::eq:
                return values_equal(current, condition.values[0], type);
            case Operator::ne:
                return !values_equal(current, condition.values[0], type);
            case Operator::in:
                for (const ColumnValue& value : condition.values) {
                    if (values_equal(current, value, type)) {
                        return true;
                    }
                }
                return false;
            case Operator::lt:
                return present && order() < 0;
            case Operator::le:
                return present && order() <= 0;
            case Operator::gt:
                return present && order() > 0;
            case Operator::ge:
                return present && order() >= 0;
            case Operator::contains:
            case Operator::contains_key:
                return contains_value(current, condition.values[0], condition.op == Operator::contains_key, type);
            case Operator::is_not:
            case Operator::like:
                break;
        }
        assert_true(false, "operator is not supported in conditions");
        return false;
    }
}
