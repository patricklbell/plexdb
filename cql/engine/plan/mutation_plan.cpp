module cql.engine.plan.mutation_plan;

import plexdb.dynamic.tagged_union;

import cql.engine.plan.where_checks;
import cql.language.term_text;
import cql.language.types;

namespace cql::planner {
    using Kind         = PlannedUpdate::Kind;
    using UpdateResult = Expected<PlannedUpdate, AutoString8>;

    static Unexpected<AutoString8> fail(AutoString8 message) {
        return Unexpected<AutoString8>{move(message)};
    }

    // `update` with `term` as its value
    static UpdateResult with_value(PlannedUpdate update, const TermWithIdentifiers& term, AutoString8 name, type::Type type) {
        auto value = plan_value(term, move(name), move(type));
        if (!value) {
            return fail(move(value.error()));
        }
        update.value = move(*value);
        return update;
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

    // the key of `col[index]`
    static Expected<PlannedValue, AutoString8> plan_element_key(const SimpleSelection::Subscript& subscript, const schema::Column& col) {
        bool       is_list = type_matches_tag<type::List>(col.type.value);
        type::Type type    = is_list ? type::create_basic(type::Basic::int_) : *type::contained_type(col.type, type_matches_tag<type::Map>(col.type.value));
        return plan_value(subscript.index, AutoString8(is_list ? "idx(" : "key(") + col.name + ")", move(type));
    }

    // ========================================================================
    // assignments
    // ========================================================================
    static UpdateResult plan_field_assignment(U64 ci, const AutoString8& field, const TermWithIdentifiers& value, const schema::Column& col) {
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
        return with_value(PlannedUpdate{.col_idx = ci, .kind = Kind::SetField, .field = *position}, value, field, udt.field_types[*position]);
    }

    static UpdateResult plan_element_assignment(
        U64 ci, const SimpleSelection::Subscript& subscript, const TermWithIdentifiers& value, const schema::Column& col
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
        auto key = plan_element_key(subscript, col);
        if (!key) {
            return fail(move(key.error()));
        }
        return with_value(
            PlannedUpdate{.col_idx = ci, .kind = Kind::SetElement, .key = move(*key)}, value, "value("_as + col.name + ")", *type::contained_type(col.type, false)
        );
    }

    // `c = c + n` or `c = c - n`
    static UpdateResult plan_counter_change(U64 ci, const Optional<CompoundForm>& form, const schema::Column& col) {
        if (!form || !form->col_on_left || (form->op != ArithmeticOperator::plus && form->op != ArithmeticOperator::minus)) {
            return fail("Invalid operation for counter column "_as + col.name);
        }
        Kind kind = form->op == ArithmeticOperator::plus ? Kind::AddToCounter : Kind::SubtractFromCounter;
        return with_value(PlannedUpdate{.col_idx = ci, .kind = kind}, *form->other, col.name, type::create_basic(type::Basic::bigint));
    }

    // `c = c + x`, `c = x + c` or `c = c - x` on a collection
    static UpdateResult plan_collection_operation(U64 ci, const CompoundForm& form, const schema::Column& col) {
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
        bool       removes_keys = removes && type_matches_tag<type::Map>(col.type.value);
        type::Type operand_type = removes_keys ? type::create_set(get<type::Map>(col.type.value).key) : col.type;
        Kind       kind         = Kind::Append;
        if (removes) {
            kind = Kind::Remove;
        } else if (!form.col_on_left) {
            kind = Kind::Prepend;
        }
        return with_value(PlannedUpdate{.col_idx = ci, .kind = kind}, *form.other, col.name, move(operand_type));
    }

    static UpdateResult plan_assignment(U64 ci, const Update::Assignment& assignment, const schema::Column& col) {
        if (col.key_kind != schema::KeyKind::None) {
            return fail("PRIMARY KEY part "_as + col.name + " found in SET part");
        }
        if (Optional<AutoString8> error = type_hint_error(outer_type_hint_basic(assignment.value), col)) {
            return fail(move(*error));
        }
        if (assignment.target.access) {
            return visit(*assignment.target.access, [&](const auto& access) -> UpdateResult {
                if constexpr (SameAs<RemoveCVRef<decltype(access)>, SimpleSelection::FieldAccess>) {
                    return plan_field_assignment(ci, access.field, assignment.value, col);
                } else {
                    return plan_element_assignment(ci, access, assignment.value, col);
                }
            });
        }
        Optional<CompoundForm> form = match_compound_form(assignment.value, col.name);
        if (type::is_counter(col.type)) {
            return plan_counter_change(ci, form, col);
        }
        if (form) {
            return plan_collection_operation(ci, *form, col);
        }
        if (names_column(assignment.value)) {
            return fail("Invalid operation for non counter column "_as + col.name);
        }
        return with_value(PlannedUpdate{.col_idx = ci, .kind = Kind::Assign}, assignment.value, col.name, col.type);
    }

    // ========================================================================
    // deletions
    // ========================================================================
    static UpdateResult plan_column_deletion(U64 ci, const SimpleSelection& selection, const schema::Column& col) {
        if (col.key_kind != schema::KeyKind::None) {
            return fail("Invalid deletion of primary key part "_as + col.name);
        }
        if (!selection.access) {
            return PlannedUpdate{.col_idx = ci, .kind = Kind::ClearColumn};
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
            return PlannedUpdate{.col_idx = ci, .kind = Kind::ClearField, .field = *position};
        }
        if (!type::is_collection(col.type)) {
            return fail("Element-based access is only supported on collection columns: "_as + col.name);
        }
        if (!type::is_multi_cell(col.type)) {
            return fail("Invalid deletion operation for frozen collection column "_as + col.name);
        }
        auto key = plan_element_key(get<SimpleSelection::Subscript>(*selection.access), col);
        if (!key) {
            return fail(move(key.error()));
        }
        return PlannedUpdate{.col_idx = ci, .kind = Kind::RemoveElement, .key = move(*key)};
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

    static Expected<RowPlan, AutoString8> plan_rows(const WhereClause& where, const schema::Table& tbl) {
        if (Optional<AutoString8> error = mutation_where_error(where, tbl)) {
            return fail(move(*error));
        }
        auto relations = plan_relations(where, tbl);
        if (!relations) {
            return fail(move(relations.error()));
        }
        return plan_mutated_rows(move(*relations), tbl);
    }

    // collections and user types merge several changes of one statement; any other column takes one
    static bool takes_several_changes(const schema::Column& col) {
        return type::is_collection(col.type) || (type_matches_tag<type::UdtRef>(col.type.value) && type::is_multi_cell(col.type));
    }

    Expected<MutationPlan, AutoString8> plan_update(const Update& stmt, const schema::Table& tbl) {
        auto rows = plan_rows(stmt.where, tbl);
        if (!rows) {
            return fail(move(rows.error()));
        }
        DynamicArray<PlannedUpdate> updates;
        DynamicArray<bool>          assigned;
        DynamicArray<bool>          assigned_whole;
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
            auto update               = plan_assignment(*ci, assignment, col);
            if (!update) {
                return fail(move(update.error()));
            }
            // @note assigning the whole column leaves no meaning for another change to it
            bool whole = update->kind == Kind::Assign;
            if (assigned[*ci] && (whole || assigned_whole[*ci] || !takes_several_changes(col))) {
                return fail("Multiple incompatible setting of column "_as + name);
            }
            assigned[*ci]       = true;
            assigned_whole[*ci] = whole;
            push_back(updates, move(*update));
        }
        if (!only_static && !rows->names_rows) {
            return fail("Some clustering keys are missing: "_as + tbl.cols[tbl.clustering_key_col_indices[0]].name);
        }
        if (only_static && rows->restricts_clustering && !condition_reads_row(stmt.if_, tbl)) {
            return fail("Invalid restrictions on clustering columns since the UPDATE statement modifies only static columns"_as);
        }
        return MutationPlan{.rows = move(*rows), .change = move(updates)};
    }

    Expected<MutationPlan, AutoString8> plan_delete(const Delete& stmt, const schema::Table& tbl) {
        auto rows = plan_rows(stmt.where, tbl);
        if (!rows) {
            return fail(move(rows.error()));
        }
        if (stmt.selections.length == 0) {
            return MutationPlan{.rows = move(*rows), .change = DeleteRows{}};
        }
        DynamicArray<PlannedUpdate> updates;
        bool                        only_static = true;
        for (const auto& selection : stmt.selections) {
            Optional<U64> ci = schema::find_column(tbl, selection.column.identifier);
            if (!ci) {
                return fail("Undefined column name "_as + selection.column.identifier);
            }
            only_static = only_static && tbl.cols[*ci].is_static;
            auto update = plan_column_deletion(*ci, selection, tbl.cols[*ci]);
            if (!update) {
                return fail(move(update.error()));
            }
            push_back(updates, move(*update));
        }
        if (only_static && rows->restricts_clustering && !condition_reads_row(stmt.if_, tbl)) {
            return fail("Invalid restrictions on clustering columns since the DELETE statement modifies only static columns"_as);
        }
        if (!only_static && !rows->names_rows) {
            if (rows->restricts_clustering) {
                return fail("Range deletions are not supported for specific columns"_as);
            }
            return fail("DELETE statements must restrict all PRIMARY KEY columns with equality relations in order to delete non static columns"_as);
        }
        return MutationPlan{.rows = move(*rows), .change = move(updates)};
    }

    // ========================================================================
    // binding
    // ========================================================================
    using Change = decltype(ColumnUpdate::change);
    // empty when the request leaves the column unchanged, as an unset value does
    using ChangeResult = Expected<Optional<Change>, AutoString8>;

    static bool is_absent(const ColumnValue& value) {
        return type_matches_tag<Null>(value);
    }

    // empty when the key is unset
    static Expected<Optional<ColumnValue>, AutoString8> bind_element_key(const PlannedValue& planned, const schema::Column& col, const EvalContext& ctx) {
        auto key = bind_value(planned, ctx);
        if (key && *key && is_absent(**key)) {
            String8 kind = type_matches_tag<type::List>(col.type.value) ? "list index" : "map key";
            return fail("Invalid null value for "_as + kind + " of " + col.name);
        }
        return key;
    }

    static Change change_to(const PlannedUpdate& update, ColumnValue value) {
        switch (update.kind) {
            case Kind::Append:
                return Append{.elements = move(value)};
            case Kind::Prepend:
                return Prepend{.elements = move(value)};
            case Kind::Remove:
                return Remove{.elements = move(value)};
            case Kind::SetField:
                return SetField{.field = update.field, .value = move(value)};
            // @note counters wrap, so negating in unsigned arithmetic keeps the smallest amount defined
            case Kind::AddToCounter:
                return AddToCounter{.amount = get<S64>(value)};
            case Kind::SubtractFromCounter:
                return AddToCounter{.amount = S64(0_u64 - U64(get<S64>(value)))};
            default:
                return Assign{.value = move(value)};
        }
    }

    static ChangeResult bind_update(const PlannedUpdate& update, const schema::Column& col, const EvalContext& ctx) {
        if (update.kind == Kind::ClearColumn) {
            return Optional<Change>{ClearColumn{}};
        }
        if (update.kind == Kind::ClearField) {
            return Optional<Change>{
                SetField{.field = update.field, .value = Null{}}
            };
        }
        Optional<ColumnValue> key;
        if (update.key) {
            auto bound = bind_element_key(*update.key, col, ctx);
            if (!bound) {
                return fail(move(bound.error()));
            }
            // @note as in Cassandra, removing an unset list index does nothing
            if (!*bound && update.kind == Kind::RemoveElement && type_matches_tag<type::List>(col.type.value)) {
                return Optional<Change>{};
            }
            if (!*bound) {
                return fail("Invalid unset value for argument in call to subscript on "_as + col.name);
            }
            key = move(*bound);
        }
        if (update.kind == Kind::RemoveElement) {
            return Optional<Change>{RemoveElement{.key = move(*key)}};
        }
        auto value = bind_value(*update.value, ctx);
        if (!value) {
            return fail(move(value.error()));
        }
        if (!*value) {
            return Optional<Change>{};
        }
        if (update.kind == Kind::SetElement) {
            return Optional<Change>{
                SetElement{.key = move(*key), .value = move(**value)}
            };
        }
        const bool is_counter = update.kind == Kind::AddToCounter || update.kind == Kind::SubtractFromCounter;
        if (is_counter && is_absent(**value)) {
            return fail("Invalid null value for counter increment/decrement"_as);
        }
        const bool is_operand = update.kind == Kind::Append || update.kind == Kind::Prepend || update.kind == Kind::Remove;
        if (is_operand && is_absent(**value)) {
            return Optional<Change>{};
        }
        return Optional<Change>{change_to(update, move(**value))};
    }

    Expected<BoundMutation, AutoString8> bind_mutation(const MutationPlan& plan, const schema::Table& tbl, const EvalContext& ctx) {
        auto values = bind_relations(plan.rows.relations, tbl, ctx);
        if (!values) {
            return fail(move(values.error()));
        }
        BoundMutation bound{.locator = bind_locator(plan.rows, *values, tbl), .change = DeleteRows{}};
        if (type_matches_tag<DeleteRows>(plan.change)) {
            return bound;
        }
        DynamicArray<ColumnUpdate> updates;
        for (const PlannedUpdate& update : get<DynamicArray<PlannedUpdate>>(plan.change)) {
            auto change = bind_update(update, tbl.cols[update.col_idx], ctx);
            if (!change) {
                return fail(move(change.error()));
            }
            if (*change) {
                push_back(updates, ColumnUpdate{.col_idx = update.col_idx, .change = move(**change)});
            }
        }
        bound.change = move(updates);
        return bound;
    }
}
