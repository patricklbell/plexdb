module cql.engine.plan.mutation_plan;

import plexdb.dynamic.tagged_union;

import cql.engine.plan.values;
import cql.engine.plan.where_checks;
import cql.language.term_text;
import cql.language.types;

namespace cql::planner {
    using Change = decltype(ColumnUpdate::change);
    // Empty when the statement leaves the column unchanged, as an unset value does
    using ChangeResult = Expected<Optional<Change>, AutoString8>;

    static Unexpected<AutoString8> fail(AutoString8 message) {
        return Unexpected<AutoString8>{move(message)};
    }

    static ChangeResult unchanged() {
        return Optional<Change>{};
    }

    static ChangeResult change_to(Change change) {
        return Optional<Change>{move(change)};
    }

    // ========================================================================
    // assignment forms
    // ========================================================================
    static bool names_column(const TermWithIdentifiers& twi) {
        return visit(twi.value, [](const auto& v) -> bool {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, AutoString8>) {
                return true;
            } else if constexpr (SameAs<T, TOIArithmeticOperation>) {
                return visit(v.value, [](const auto& operation) -> bool {
                    using O = RemoveCVRef<decltype(operation)>;
                    if constexpr (SameAs<O, TOIUnaryMinus>) {
                        return names_column(operation.operand);
                    } else {
                        return names_column(operation.lhs) || names_column(operation.rhs);
                    }
                });
            } else {
                return false;
            }
        });
    }

    Optional<CompoundForm> match_compound_form(const TermWithIdentifiers& twi, String8 column) {
        if (!type_matches_tag<TOIArithmeticOperation>(twi.value)) {
            return {};
        }
        const auto& operation = get<TOIArithmeticOperation>(twi.value);
        if (!type_matches_tag<TOIBinaryArithmetic>(operation.value)) {
            return {};
        }
        const auto& binary    = get<TOIBinaryArithmetic>(operation.value);
        auto        is_column = [&](const TermWithIdentifiers& side) {
            return type_matches_tag<AutoString8>(side.value) && get<AutoString8>(side.value) == column;
        };
        if (is_column(binary.lhs) && !names_column(binary.rhs)) {
            return CompoundForm{.op = binary.op, .col_on_left = true, .other = &binary.rhs};
        }
        if (is_column(binary.rhs) && !names_column(binary.lhs)) {
            return CompoundForm{.op = binary.op, .col_on_left = false, .other = &binary.lhs};
        }
        return {};
    }

    static AutoString8 assigned_text(const TermWithIdentifiers& value) {
        return type_matches_tag<Literal>(value.value) ? term_text(Term{.value = get<Literal>(value.value)}) : "?"_as;
    }

    // ========================================================================
    // parts of a column
    // ========================================================================
    static Expected<U64, AutoString8> field_position(const type::UDT& udt, String8 field, const schema::Column& col) {
        for (U64 i = 0; i < udt.field_names.length; i++) {
            if (udt.field_names[i] == field) {
                return i;
            }
        }
        return fail("UDT column "_as + col.name + " does not have a field named " + field);
    }

    // the key of `col[index]`; empty when the key is unset
    static Expected<Optional<ColumnValue>, AutoString8> element_key(
        const SimpleSelection::Subscript& subscript, const schema::Column& col, const EvalContext& ctx
    ) {
        bool      is_list = type_matches_tag<type::List>(col.type.value);
        Evaluated key     = evaluate(subscript.index, ctx);
        if (is_unset(key)) {
            return Optional<ColumnValue>{};
        }
        if (is_null(key)) {
            return fail("Invalid null value for "_as + (is_list ? "list index" : "map key") + " of " + col.name);
        }
        type::Type type     = is_list ? type::create_basic(type::Basic::int_) : *type::contained_type(col.type, type_matches_tag<type::Map>(col.type.value));
        auto       resolved = resolve_value(key, AutoString8(is_list ? "idx(" : "key(") + col.name + ")", type, ctx);
        if (!resolved) {
            return fail(move(resolved.error()));
        }
        return Optional<ColumnValue>{move(*resolved)};
    }

    static AutoString8 unset_element_key(const schema::Column& col) {
        return "Invalid unset value for argument in call to subscript on "_as + col.name;
    }

    // ========================================================================
    // assignments
    // ========================================================================
    static ChangeResult plan_field_assignment(
        const AutoString8& field, const TermWithIdentifiers& value, const schema::Column& col, const EvalContext& ctx
    ) {
        bool is_udt = type_matches_tag<type::UdtRef>(col.type.value);
        if (!is_udt || get<type::UdtRef>(col.type.value).frozen) {
            String8 kind = is_udt ? "frozen UDT" : "non-UDT";
            return fail("Invalid operation ("_as + col.name + "." + field + " = " + assigned_text(value) + ") for " + kind + " column " + col.name);
        }
        if (names_column(value)) {
            return fail("Field assignment must not reference other columns: "_as + col.name);
        }
        const type::UDT& udt      = *get<type::UdtRef>(col.type.value).udt;
        auto             position = field_position(udt, field, col);
        if (!position) {
            return fail(move(position.error()));
        }
        Evaluated evaluated = evaluate(value, ctx);
        if (is_unset(evaluated)) {
            return unchanged();
        }
        auto resolved = resolve_value(evaluated, field, udt.field_types[*position], ctx);
        if (!resolved) {
            return fail(move(resolved.error()));
        }
        return change_to(SetField{.field = *position, .value = move(*resolved)});
    }

    static ChangeResult plan_element_assignment(
        const SimpleSelection::Subscript& subscript, const TermWithIdentifiers& value, const schema::Column& col,
        const EvalContext& ctx
    ) {
        if (!type::is_collection(col.type)) {
            return fail("Element-based access is only supported on collection columns: "_as + col.name);
        }
        if (!type::is_multi_cell(col.type)) {
            return fail("Invalid operation ("_as + col.name + "[" + term_text(subscript.index) + "] = " + assigned_text(value) + ") for frozen collection column " + col.name);
        }
        if (type_matches_tag<type::Set>(col.type.value)) {
            return fail("Subscript-based assignment is not supported on sets: "_as + col.name);
        }
        if (names_column(value)) {
            return fail("Element-based assignment must not reference other columns: "_as + col.name);
        }
        auto key = element_key(subscript, col, ctx);
        if (!key) {
            return fail(move(key.error()));
        }
        if (!*key) {
            return fail(unset_element_key(col));
        }
        Evaluated evaluated = evaluate(value, ctx);
        if (is_unset(evaluated)) {
            return unchanged();
        }
        auto resolved = resolve_value(evaluated, "value("_as + col.name + ")", *type::contained_type(col.type, false), ctx);
        if (!resolved) {
            return fail(move(resolved.error()));
        }
        return change_to(SetElement{.key = move(**key), .value = move(*resolved)});
    }

    // `c = c + n` or `c = c - n`
    static ChangeResult plan_counter_change(const Optional<CompoundForm>& form, const schema::Column& col, const EvalContext& ctx) {
        if (!form || !form->col_on_left || (form->op != ArithmeticOperator::plus && form->op != ArithmeticOperator::minus)) {
            return fail("Invalid operation for counter column "_as + col.name);
        }
        Evaluated evaluated = evaluate(*form->other, ctx);
        if (is_unset(evaluated)) {
            return unchanged();
        }
        if (is_null(evaluated)) {
            return fail("Invalid null value for counter increment/decrement"_as);
        }
        auto amount = resolve_value(evaluated, col.name, type::create_basic(type::Basic::bigint), ctx);
        if (!amount) {
            return fail(move(amount.error()));
        }
        // @note counters wrap, so negating in unsigned arithmetic keeps the smallest amount defined
        S64 n = get<S64>(*amount);
        return change_to(AddToCounter{.amount = form->op == ArithmeticOperator::plus ? n : S64(0_u64 - U64(n))});
    }

    // `c = c + x`, `c = x + c` or `c = c - x` on a collection
    static ChangeResult plan_collection_operation(const CompoundForm& form, const schema::Column& col, const EvalContext& ctx) {
        if (!type::is_collection(col.type)) {
            return fail("Invalid operation for non counter column "_as + col.name);
        }
        if (!type::is_multi_cell(col.type)) {
            return fail("Invalid operation for frozen collection column "_as + col.name);
        }
        bool adds    = form.op == ArithmeticOperator::plus;
        bool removes = form.op == ArithmeticOperator::minus;
        if (!adds && !removes) {
            return fail("Only + and - are valid compound operators on collections: "_as + col.name);
        }
        if (removes && !form.col_on_left) {
            return fail("Subtraction with a collection on the right is not supported: "_as + col.name);
        }
        // @note only a list has a front to add to
        if (adds && !form.col_on_left && !type_matches_tag<type::List>(col.type.value)) {
            return fail("Invalid operation ("_as + col.name + " = " + assigned_text(*form.other) + " + " + col.name + ") for non list column " + col.name);
        }
        Evaluated evaluated = evaluate(*form.other, ctx);
        if (is_unset(evaluated) || is_null(evaluated)) {
            return unchanged();
        }
        bool       removes_keys = removes && type_matches_tag<type::Map>(col.type.value);
        type::Type operand_type = removes_keys ? type::create_set(get<type::Map>(col.type.value).key) : col.type;
        auto       elements     = resolve_value(evaluated, col.name, operand_type, ctx);
        if (!elements) {
            return fail(move(elements.error()));
        }
        if (removes) {
            return change_to(Remove{.elements = move(*elements)});
        }
        if (!form.col_on_left) {
            return change_to(Prepend{.elements = move(*elements)});
        }
        return change_to(Append{.elements = move(*elements)});
    }

    static ChangeResult plan_assignment(const Update::Assignment& assignment, const schema::Column& col, const EvalContext& ctx) {
        if (col.key_kind != schema::KeyKind::None) {
            return fail("PRIMARY KEY part "_as + col.name + " found in SET part");
        }
        if (Optional<AutoString8> error = type_hint_error(outer_type_hint_basic(assignment.value), col)) {
            return fail(move(*error));
        }
        if (assignment.target.access) {
            return visit(*assignment.target.access, [&](const auto& access) -> ChangeResult {
                if constexpr (SameAs<RemoveCVRef<decltype(access)>, SimpleSelection::FieldAccess>) {
                    return plan_field_assignment(access.field, assignment.value, col, ctx);
                } else {
                    return plan_element_assignment(access, assignment.value, col, ctx);
                }
            });
        }
        Optional<CompoundForm> form = match_compound_form(assignment.value, col.name);
        if (type::is_counter(col.type)) {
            return plan_counter_change(form, col, ctx);
        }
        if (form) {
            return plan_collection_operation(*form, col, ctx);
        }
        if (names_column(assignment.value)) {
            return fail("Invalid operation for non counter column "_as + col.name);
        }
        Evaluated evaluated = evaluate(assignment.value, ctx);
        if (is_unset(evaluated)) {
            return unchanged();
        }
        auto value = resolve_value(evaluated, col.name, col.type, ctx);
        if (!value) {
            return fail(move(value.error()));
        }
        return change_to(Assign{.value = move(*value)});
    }

    // ========================================================================
    // deletions
    // ========================================================================
    static ChangeResult plan_column_deletion(const SimpleSelection& selection, const schema::Column& col, const EvalContext& ctx) {
        if (col.key_kind != schema::KeyKind::None) {
            return fail("Invalid deletion of primary key part "_as + col.name);
        }
        if (!selection.access) {
            return change_to(ClearColumn{});
        }
        if (type_matches_tag<SimpleSelection::FieldAccess>(*selection.access)) {
            if (!type_matches_tag<type::UdtRef>(col.type.value)) {
                return fail("Invalid field deletion operation for non-UDT column "_as + col.name);
            }
            const auto& udt = get<type::UdtRef>(col.type.value);
            if (udt.frozen) {
                return fail("Frozen UDT column "_as + col.name + " does not support field deletion");
            }
            auto position = field_position(*udt.udt, get<SimpleSelection::FieldAccess>(*selection.access).field, col);
            if (!position) {
                return fail(move(position.error()));
            }
            return change_to(SetField{.field = *position, .value = Null{}});
        }
        if (!type::is_collection(col.type)) {
            return fail("Element-based access is only supported on collection columns: "_as + col.name);
        }
        if (!type::is_multi_cell(col.type)) {
            return fail("Invalid deletion operation for frozen collection column "_as + col.name);
        }
        auto key = element_key(get<SimpleSelection::Subscript>(*selection.access), col, ctx);
        if (!key) {
            return fail(move(key.error()));
        }
        if (*key) {
            return change_to(RemoveElement{.key = move(**key)});
        }
        // @note as in Cassandra, an unset list index deletes nothing and an unset map key is an error
        if (type_matches_tag<type::List>(col.type.value)) {
            return unchanged();
        }
        return fail(unset_element_key(col));
    }

    // ========================================================================
    // statements
    // ========================================================================
    // whether an IF condition reads a regular column, which needs the row's full clustering key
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

    static Expected<MutatedRows, AutoString8> plan_rows(const WhereClause& where, const schema::Table& tbl, const EvalContext& ctx) {
        if (Optional<AutoString8> error = mutation_where_error(where, tbl, ctx)) {
            return fail(move(*error));
        }
        return mutated_rows(where, tbl, ctx);
    }

    // whether the statement names exact clustering keys, rather than a range of them
    static bool names_rows(const MutatedRows& rows, const schema::Table& tbl) {
        for (const engine::KeyBounds& range : rows.clustering) {
            if (!range.is_equality) {
                return !schema::has_clustering_keys(tbl);
            }
        }
        return true;
    }

    // collections and user types merge several changes of one statement; any other column takes one
    static bool takes_several_changes(const schema::Column& col) {
        return type::is_collection(col.type) || (type_matches_tag<type::UdtRef>(col.type.value) && type::is_multi_cell(col.type));
    }

    Expected<MutationPlan, AutoString8> plan_update(const Update& stmt, const schema::Table& tbl, const EvalContext& ctx) {
        auto rows = plan_rows(stmt.where, tbl, ctx);
        if (!rows) {
            return fail(move(rows.error()));
        }
        DynamicArray<ColumnUpdate> updates;
        DynamicArray<bool>         assigned;
        DynamicArray<bool>         assigned_whole;
        resize(assigned, tbl.cols.length);
        resize(assigned_whole, tbl.cols.length);
        bool only_static = true;
        for (const auto& assignment : stmt.assignments) {
            const AutoString8& name = assignment.target.column.identifier;
            Optional<U64>      ci   = schema::find_column(tbl, name);
            if (!ci) {
                return fail("Undefined column name "_as + name);
            }
            const schema::Column& col = tbl.cols[*ci];
            only_static               = only_static && col.is_static;
            auto change               = plan_assignment(assignment, col, ctx);
            if (!change) {
                return fail(move(change.error()));
            }
            // @note assigning the whole column leaves no meaning for another change to it
            bool whole = *change && type_matches_tag<Assign>(**change);
            if (assigned[*ci] && (whole || assigned_whole[*ci] || !takes_several_changes(col))) {
                return fail("Multiple incompatible setting of column "_as + name);
            }
            assigned[*ci]       = true;
            assigned_whole[*ci] = whole;
            if (*change) {
                push_back(updates, ColumnUpdate{.col_idx = *ci, .change = move(**change)});
            }
        }
        if (!only_static && !names_rows(*rows, tbl)) {
            return fail("Some clustering keys are missing: "_as + tbl.cols[tbl.clustering_key_col_indices[0]].name);
        }
        if (only_static && rows->restricts_clustering && !condition_reads_row(stmt.if_, tbl)) {
            return fail("Invalid restrictions on clustering columns since the UPDATE statement modifies only static columns"_as);
        }
        return MutationPlan{.rows = move(*rows), .change = move(updates)};
    }

    Expected<MutationPlan, AutoString8> plan_delete(const Delete& stmt, const schema::Table& tbl, const EvalContext& ctx) {
        auto rows = plan_rows(stmt.where, tbl, ctx);
        if (!rows) {
            return fail(move(rows.error()));
        }
        if (stmt.selections.length == 0) {
            return MutationPlan{.rows = move(*rows), .change = DeleteRows{}};
        }
        DynamicArray<ColumnUpdate> updates;
        bool                       only_static = true;
        for (const auto& selection : stmt.selections) {
            Optional<U64> ci = schema::find_column(tbl, selection.column.identifier);
            if (!ci) {
                return fail("Undefined column name "_as + selection.column.identifier);
            }
            only_static = only_static && tbl.cols[*ci].is_static;
            auto change = plan_column_deletion(selection, tbl.cols[*ci], ctx);
            if (!change) {
                return fail(move(change.error()));
            }
            if (*change) {
                push_back(updates, ColumnUpdate{.col_idx = *ci, .change = move(**change)});
            }
        }
        if (only_static && rows->restricts_clustering && !condition_reads_row(stmt.if_, tbl)) {
            return fail("Invalid restrictions on clustering columns since the DELETE statement modifies only static columns"_as);
        }
        if (!only_static && !names_rows(*rows, tbl)) {
            if (rows->restricts_clustering) {
                return fail("Range deletions are not supported for specific columns"_as);
            }
            return fail("DELETE statements must restrict all PRIMARY KEY columns with equality relations in order to delete non static columns"_as);
        }
        return MutationPlan{.rows = move(*rows), .change = move(updates)};
    }
}
