module cql.engine.plan.selection;

import plexdb.dynamic.tagged_union;

import cql.engine.execute.arithmetic;
import cql.engine.storage.io;
import cql.language.column_value;
import cql.language.term_text;

namespace cql::planner {
    struct SelectionLowering {
        const schema::Table& tbl;
        const EvalContext*   ctx; // null while the request's values are not known
        ProjectionPlan&      projection;
        // a term's value was needed and is not known, which leaves the projection meaningless
        bool needs_values = false;
    };

    static Evaluated term_value(SelectionLowering& l, const Term& term) {
        if (l.ctx != nullptr) {
            return evaluate(term, *l.ctx);
        }
        if (is_constant(term)) {
            return evaluate(term);
        }
        l.needs_values = true;
        return Evaluated{Literal{Null{}}};
    }

    // a selector's root node, and its name as Cassandra labels a result column
    struct Lowered {
        U32         node;
        AutoString8 label;
    };

    using LowerResult = Expected<Lowered, AutoString8>;

    static LowerResult fail(AutoString8 message) {
        return Unexpected<AutoString8>{move(message)};
    }

    static LowerResult push_node(SelectionLowering& l, SelectNode node, AutoString8 label) {
        push_back(l.projection.nodes, move(node));
        return Lowered{.node = U32(l.projection.nodes.length - 1), .label = move(label)};
    }

    static const type::Type& type_of(const SelectionLowering& l, const LowerResult& lowered) {
        return l.projection.nodes[lowered->node].type;
    }

    static LowerResult lower_selector(SelectionLowering& l, const Select::Selector& selector, bool in_aggregate);

    static LowerResult lower_typed_term(SelectionLowering& l, const Term& term, const type::Type& type) {
        Optional<ColumnValue> value = io::resolve_evaluated(term_value(l, term), type, l.ctx != nullptr ? *l.ctx : EvalContext{});
        if (!value) {
            return fail("Invalid term in selection clause for type "_as + to_str(type));
        }
        AutoString8 label = type_matches_tag<TypeHint>(term.value) ? term_text(term) : to_str(*value, type);
        return push_node(l, SelectNode{.value = SelectNode::Constant{move(*value)}, .type = type}, move(label));
    }

    static LowerResult lower_term(SelectionLowering& l, const Term& term) {
        Optional<type::Basic> type = outer_type_hint_basic(term);
        if (!type) {
            return fail("Cannot infer type for term "_as + term_text(term) + " in selection clause (try using a cast to force a type)");
        }
        return lower_typed_term(l, term, type::create_basic(*type));
    }

    static LowerResult lower_column(SelectionLowering& l, const ColumnName& name) {
        Optional<U64> ci = schema::find_column(l.tbl, name.identifier);
        if (!ci) {
            return fail("Undefined column name "_as + name.identifier);
        }
        const schema::Column& col = l.tbl.cols[*ci];
        return push_node(l, SelectNode{.value = SelectNode::Column{*ci}, .type = col.type}, col.name);
    }

    static LowerResult lower_count(SelectionLowering& l, bool in_aggregate) {
        if (in_aggregate) {
            return fail("aggregate functions cannot be used as arguments of aggregate functions"_as);
        }
        l.projection.is_aggregate = true;
        SelectNode::AggregateCall count{.kind = functions::Aggregate::CountRows, .slot = l.projection.aggregate_slots++, .arg = {}};
        return push_node(l, SelectNode{.value = move(count), .type = type::create_basic(type::Basic::bigint)}, "count"_as);
    }

    // ttl(...) and writetime(...) take a column outside the primary key
    static LowerResult lower_cell_meta(SelectionLowering& l, const Select::Function& fn, SelectNode::Meta meta) {
        bool    is_ttl = meta == SelectNode::Meta::Ttl;
        String8 name   = is_ttl ? "ttl" : "writetime";
        if (fn.arguments.length != 1 || !type_matches_tag<ColumnName>(fn.arguments[0].value)) {
            return fail(AutoString8(name) + " requires a single column argument");
        }
        const AutoString8& argument = get<ColumnName>(fn.arguments[0].value).identifier;
        Optional<U64>      ci       = schema::find_column(l.tbl, argument);
        if (!ci) {
            return fail("Undefined column name "_as + argument);
        }
        const schema::Column& col = l.tbl.cols[*ci];
        if (col.key_kind != schema::KeyKind::None) {
            return fail("Cannot use selection function "_as + name + " on PRIMARY KEY part " + argument);
        }
        if (type::is_collection(col.type)) {
            return fail("Cannot use selection function "_as + name + " on collection column " + argument);
        }
        type::Type type = type::create_basic(is_ttl ? type::Basic::int_ : type::Basic::bigint);
        return push_node(l, SelectNode{
                                .value = SelectNode::CellMeta{.col_idx = *ci, .meta = meta},
                                  .type = move(type)
        },
                         AutoString8(name) + "(" + col.name + ")");
    }

    // token(...) takes a column of the type of each partition key column
    static LowerResult lower_token(SelectionLowering& l, const Select::Function& fn) {
        const DynamicArray<U64>& key = l.tbl.partition_key_col_indices;
        if (fn.arguments.length != key.length) {
            return fail(fmt("Invalid number of arguments in call to function system.token: %llu required but %llu provided", (unsigned long long)key.length, (unsigned long long)fn.arguments.length));
        }
        DynamicArray<U32>                 args;
        DynamicArray<functions::Argument> resolution_args;
        AutoString8                       label("system.token(");
        for (U64 i = 0; i < key.length; i++) {
            const type::Type& type = l.tbl.cols[key[i]].type;
            if (!type_matches_tag<ColumnName>(fn.arguments[i].value)) {
                return fail("Invalid arguments to function 'token': arguments must be partition key column references"_as);
            }
            const ColumnName& name = get<ColumnName>(fn.arguments[i].value);
            Optional<U64>     ci   = schema::find_column(l.tbl, name.identifier);
            if (!ci) {
                return fail("Invalid arguments to function 'token': name "_as + name.identifier + " doesn't exist");
            }
            if (l.tbl.cols[*ci].type != type) {
                return fail("Type error: "_as + name.identifier + " cannot be passed as argument " + to_str(i) + " of function system.token of type " + to_str(type));
            }
            LowerResult arg = lower_column(l, name);
            push_back(args, arg->node);
            push_back(resolution_args, functions::Argument{.type = type, .literal = nullptr, .text = {}});
            label = label + (i > 0 ? ", " : "") + arg->label;
        }
        auto resolved = functions::resolve("token", resolution_args, &l.tbl);
        if (!resolved) {
            return fail(move(resolved.error()));
        }
        SelectNode::Call call{.function = resolved->id, .parameters = move(resolved->parameters), .args = move(args)};
        return push_node(l, SelectNode{.value = move(call), .type = type::create_basic(type::Basic::bigint)}, label + ")");
    }

    static bool is_count_of_constant(SelectionLowering& l, const Select::Function& fn, String8 name) {
        if (name != "count" || fn.arguments.length != 1 || !type_matches_tag<Term>(fn.arguments[0].value)) {
            return false;
        }
        Evaluated argument = term_value(l, get<Term>(fn.arguments[0].value));
        return type_matches_tag<Literal>(argument.value) && !is_null(argument);
    }

    static LowerResult lower_call(SelectionLowering& l, const Select::Function& fn, String8 name, bool in_aggregate) {
        const U64                         n = fn.arguments.length;
        DynamicArray<Optional<Lowered>>   lowered;
        DynamicArray<Evaluated>           constants;
        DynamicArray<functions::Argument> args;
        resize(lowered, n);
        reserve(constants, n);
        // a term's type comes from the parameter it is passed to, so terms are lowered once the
        // call is resolved
        for (U64 i = 0; i < n; i++) {
            const Select::Selector& arg = fn.arguments[i];
            if (type_matches_tag<Term>(arg.value)) {
                const Term&           term  = get<Term>(arg.value);
                const Evaluated&      value = push_back(constants, term_value(l, term));
                Optional<type::Basic> hint  = outer_type_hint_basic(term);
                push_back(args, functions::Argument{
                                    .type    = hint ? Optional<type::Type>{type::create_basic(*hint)} : Optional<type::Type>{},
                                    .literal = type_matches_tag<Literal>(value.value) ? &get<Literal>(value.value) : nullptr,
                                    .text    = {},
                                });
                continue;
            }
            LowerResult result = lower_selector(l, arg, in_aggregate);
            if (!result) {
                return result;
            }
            lowered[i] = move(*result);
            push_back(
                args,
                functions::Argument{.type = l.projection.nodes[lowered[i]->node].type, .literal = nullptr, .text = lowered[i]->label}
            );
        }
        auto resolved = functions::resolve(name, args, &l.tbl);
        if (!resolved) {
            return fail(move(resolved.error()));
        }
        AutoString8       label = "system."_as + resolved->name + "(";
        DynamicArray<U32> nodes;
        for (U64 i = 0; i < n; i++) {
            if (!lowered[i]) {
                LowerResult result = lower_typed_term(l, get<Term>(fn.arguments[i].value), resolved->parameters[i]);
                if (!result) {
                    return result;
                }
                lowered[i] = move(*result);
            }
            push_back(nodes, lowered[i]->node);
            label = label + (i > 0 ? ", " : "") + lowered[i]->label;
        }
        label = label + ")";
        if (resolved->aggregate != functions::Aggregate::None) {
            l.projection.is_aggregate = true;
            SelectNode::AggregateCall call{.kind = resolved->aggregate, .slot = l.projection.aggregate_slots++, .arg = n > 0 ? Optional<U32>{nodes[0]} : Optional<U32>{}};
            return push_node(l, SelectNode{.value = move(call), .type = move(resolved->return_type)}, move(label));
        }
        SelectNode::Call call{.function = resolved->id, .parameters = move(resolved->parameters), .args = move(nodes)};
        return push_node(l, SelectNode{.value = move(call), .type = move(resolved->return_type)}, move(label));
    }

    static LowerResult lower_function(SelectionLowering& l, const Select::Function& fn, bool in_aggregate) {
        AutoString8 name = fn.function_name;
        to_lowercase_inplace(name);
        if (name == "ttl" || name == "writetime") {
            return lower_cell_meta(l, fn, name == "ttl" ? SelectNode::Meta::Ttl : SelectNode::Meta::Writetime);
        }
        if (name == "token") {
            return lower_token(l, fn);
        }
        bool aggregate = functions::is_aggregate(name);
        if (aggregate && in_aggregate) {
            return fail("aggregate functions cannot be used as arguments of aggregate functions"_as);
        }
        if (is_count_of_constant(l, fn, name)) {
            return lower_count(l, in_aggregate);
        }
        if (!functions::is_known(name)) {
            return fail(starts_with(name, "similarity_") ? AutoString8(UNSUPPORTED_VECTOR_SEARCH) : "Unknown function "_as + fn.function_name);
        }
        if (functions::is_from_json(name)) {
            return fail("fromJson() cannot be used in the selection clause of a SELECT statement"_as);
        }
        return lower_call(l, fn, name, in_aggregate || aggregate);
    }

    static LowerResult lower_cast(SelectionLowering& l, const Select::Cast& cast, bool in_aggregate) {
        LowerResult base = lower_selector(l, cast.column, in_aggregate);
        if (!base) {
            return base;
        }
        Optional<type::Basic> from = type::as_basic(type_of(l, base));
        if (!from || !type_matches_tag<type::Basic>(cast.to.value)) {
            return fail(base->label + " of type " + to_str(type_of(l, base)) + " cannot be cast to a non-native type");
        }
        type::Basic to = get<type::Basic>(cast.to.value);
        if (*from == to) {
            return base;
        }
        if (!functions::can_cast(*from, to)) {
            return fail(base->label + " of type " + to_str(*from) + " cannot be cast to " + to_str(to));
        }
        AutoString8 label = "cast("_as + base->label + " as " + to_str(to) + ")";
        return push_node(l, SelectNode{
                                .value = SelectNode::Cast{.base = base->node, .from = *from, .to = to},
                                  .type = type::create_basic(to)
        },
                         move(label));
    }

    static LowerResult lower_field(SelectionLowering& l, const Select::Field& field, bool in_aggregate) {
        LowerResult base = lower_selector(l, field.base, in_aggregate);
        if (!base) {
            return base;
        }
        const type::Type& type = type_of(l, base);
        if (!type_matches_tag<type::UdtRef>(type.value)) {
            return fail("Invalid field selection: "_as + base->label + " of type " + to_str(type) + " is not a user type");
        }
        const type::UDT& udt = *get<type::UdtRef>(type.value).udt;
        for (U64 i = 0; i < udt.field_names.length; i++) {
            if (udt.field_names[i] == field.field) {
                return push_node(l, SelectNode{
                                        .value = SelectNode::Field{.base = base->node, .field = i},
                                          .type = udt.field_types[i]
                },
                                 base->label + "." + field.field);
            }
        }
        return fail(base->label + " of type " + to_str(type) + " has no field " + field.field);
    }

    static LowerResult lower_element(SelectionLowering& l, const Select::Element& element, bool in_aggregate) {
        LowerResult base = lower_selector(l, element.base, in_aggregate);
        if (!base) {
            return base;
        }
        type::Type collection = type_of(l, base);
        if (type_matches_tag<type::List>(collection.value)) {
            return fail("Element selection is only allowed on sets and maps, but "_as + base->label + " is a list");
        }
        if (!type::is_collection(collection)) {
            return fail("Invalid element selection: "_as + base->label + " is of type " + to_str(collection) + " is not a collection");
        }
        const type::Type& key   = *type::contained_type(collection, type_matches_tag<type::Map>(collection.value));
        const type::Type& value = *type::contained_type(collection, false);

        SelectNode::Element node{.base = base->node, .from = {}, .to = {}, .slice = element.slice};
        AutoString8         label = base->label + "[";
        if (element.from) {
            LowerResult from = lower_typed_term(l, *element.from, key);
            if (!from) {
                return from;
            }
            node.from = from->node;
            label += element.slice ? term_text(*element.from) : from->label;
        }
        if (element.slice) {
            label += "..";
        }
        if (element.to) {
            LowerResult to = lower_typed_term(l, *element.to, key);
            if (!to) {
                return to;
            }
            node.to = to->node;
            label += term_text(*element.to);
        }
        return push_node(l, SelectNode{.value = move(node), .type = element.slice ? collection : value}, label + "]");
    }

    static LowerResult lower_tuple(SelectionLowering& l, const Select::Tuple& tuple, bool in_aggregate) {
        type::Tuple       type;
        DynamicArray<U32> elements;
        AutoString8       label("(");
        for (const Select::Selector& selector : tuple.elements) {
            LowerResult element = lower_selector(l, selector, in_aggregate);
            if (!element) {
                return element;
            }
            label = label + (elements.length > 0 ? ", " : "") + element->label;
            push_back(type.elements, type_of(l, element));
            push_back(elements, element->node);
        }
        return push_node(l, SelectNode{.value = SelectNode::Tuple{move(elements)}, .type = type::Type{.value = move(type)}}, label + ")");
    }

    // ========================================================================
    // arithmetic
    // ========================================================================
    // the type of a term that only its own form gives: its hint, or that of a constant
    static Optional<type::Basic> operand_type(SelectionLowering& l, const Term& term) {
        if (Optional<type::Basic> hint = outer_type_hint_basic(term)) {
            return hint;
        }
        Evaluated value = term_value(l, term);
        return type_matches_tag<Literal>(value.value) ? functions::constant_type(get<Literal>(value.value)) : Optional<type::Basic>{};
    }

    static AutoString8 parenthesized(AutoString8 label, U8 pairs) {
        for (U8 i = 0; i < pairs; i++) {
            label = "("_as + label + ")";
        }
        return label;
    }

    // @note the node of a term whose type is unknown is not set
    struct ArithmeticOperand {
        AutoString8           label;
        Optional<U32>         node     = {};
        Optional<type::Basic> type     = {};
        bool                  constant = false;
    };

    static Expected<ArithmeticOperand, AutoString8> lower_operand(SelectionLowering& l, const Select::Selector& selector, bool in_aggregate) {
        ArithmeticOperand out;
        LowerResult       lowered = Lowered{};
        if (type_matches_tag<Term>(selector.value)) {
            const Term& term = get<Term>(selector.value);
            out.type         = operand_type(l, term);
            out.constant     = !outer_type_hint_basic(term);
            out.label        = parenthesized(term_text(term), selector.parentheses);
            if (!out.type) {
                return out;
            }
            lowered = lower_typed_term(l, term, type::create_basic(*out.type));
        } else {
            lowered = lower_selector(l, selector, in_aggregate);
        }
        if (!lowered) {
            return Unexpected<AutoString8>{move(lowered.error())};
        }
        if (!type_matches_tag<Term>(selector.value)) {
            out.label = move(lowered->label);
            out.type  = type::as_basic(type_of(l, lowered));
        }
        out.node = lowered->node;
        return out;
    }

    // whether Cassandra finds more than one operator that the operands might be meant for
    static bool is_ambiguous(const ArithmeticOperand& a, const ArithmeticOperand& b) {
        if (!a.node || !b.node) {
            return true;
        }
        if (!a.type || !b.type) {
            return false;
        }
        auto is_time_like = [](type::Basic t) {
            return t == type::Basic::timestamp || type::is_numeric(t);
        };
        bool on_timestamp = (*a.type == type::Basic::timestamp || *b.type == type::Basic::timestamp) && is_time_like(*a.type) && is_time_like(*b.type);
        // @note a string constant might be a date or a timestamp
        bool moves_string = a.constant && type::is_text(*a.type) && *b.type == type::Basic::duration;
        return on_timestamp || moves_string;
    }

    static LowerResult lower_arithmetic(SelectionLowering& l, const Select::Arithmetic& arithmetic, bool in_aggregate) {
        auto a = lower_operand(l, arithmetic.lhs, in_aggregate);
        if (!a) {
            return fail(move(a.error()));
        }
        auto b = lower_operand(l, arithmetic.rhs, in_aggregate);
        if (!b) {
            return fail(move(b.error()));
        }
        const String8 op = operator_text(arithmetic.op);
        if (is_ambiguous(*a, *b)) {
            return fail("Ambiguous '"_as + op + "' operation with args " + a->label + " and " + b->label + ": use type hint to disambiguate, example '(int) ?'");
        }
        Optional<type::Basic> type = a->type && b->type ? arithmetic::result_type(arithmetic.op, *a->type, *b->type) : Optional<type::Basic>{};
        if (!type) {
            return fail("the '"_as + op + "' operation is not supported between " + a->label + " and " + b->label);
        }
        SelectNode::Arithmetic node{.op = arithmetic.op, .lhs = *a->node, .rhs = *b->node, .lhs_type = *a->type, .rhs_type = *b->type};
        return push_node(l, SelectNode{.value = move(node), .type = type::create_basic(*type)}, a->label + " " + op + " " + b->label);
    }

    static LowerResult lower_negation(SelectionLowering& l, const Select::Negation& negation, bool in_aggregate) {
        auto operand = lower_operand(l, negation.operand, in_aggregate);
        if (!operand) {
            return fail(move(operand.error()));
        }
        if (!operand->node || !operand->type || !type::is_numeric(*operand->type)) {
            return fail("the '-' operation is not supported on "_as + operand->label);
        }
        type::Basic type = *operand->type == type::Basic::counter ? type::Basic::bigint : *operand->type;
        return push_node(l, SelectNode{
                                .value = SelectNode::Negation{.operand = *operand->node, .operand_type = *operand->type},
                                  .type = type::create_basic(type)
        },
                         "-"_as + operand->label);
    }

    // a hint only confirms the type an expression has, or names one its values can be read as
    static LowerResult lower_hint(SelectionLowering& l, const Select::Hint& hint, bool in_aggregate) {
        LowerResult operand = lower_selector(l, hint.operand, in_aggregate);
        if (!operand) {
            return operand;
        }
        const type::Type  type   = type_of(l, operand);
        const AutoString8 hinted = to_str(hint.type);
        AutoString8       label  = "("_as + hinted + ")" + operand->label;
        if (to_str(type) == hinted) {
            return Lowered{.node = operand->node, .label = move(label)};
        }
        Optional<type::Basic> from = type::as_basic(type);
        Optional<type::Basic> to   = type_matches_tag<type::Basic>(hint.type.value) ? Optional<type::Basic>{get<type::Basic>(hint.type.value)} : Optional<type::Basic>{};
        if (!from || !to || *to == type::Basic::blob || !functions::value_compatible(type::create_basic(*to), type)) {
            return fail("Cannot assign value "_as + label + " to " + label + " of type " + hinted);
        }
        // @note only a varint is stored otherwise than the types it can be read from
        const type::Basic stored = *from == type::Basic::timestamp ? type::Basic::bigint : *from;
        return push_node(l, SelectNode{
                                .value = SelectNode::Cast{.base = operand->node, .from = *to == type::Basic::varint ? stored : *to, .to = *to},
                                  .type = type::create_basic(*to)
        },
                         move(label));
    }

    static LowerResult lower_unparenthesized(SelectionLowering& l, const Select::Selector& selector, bool in_aggregate) {
        return visit(selector.value, [&](const auto& s) -> LowerResult {
            using T = RemoveCVRef<decltype(s)>;
            if constexpr (SameAs<T, ColumnName>) {
                return lower_column(l, s);
            } else if constexpr (SameAs<T, Select::Count>) {
                return lower_count(l, in_aggregate);
            } else if constexpr (SameAs<T, Select::Function>) {
                return lower_function(l, s, in_aggregate);
            } else if constexpr (SameAs<T, Term>) {
                return lower_term(l, s);
            } else if constexpr (SameAs<T, Select::Cast>) {
                return lower_cast(l, s, in_aggregate);
            } else if constexpr (SameAs<T, Select::Field>) {
                return lower_field(l, s, in_aggregate);
            } else if constexpr (SameAs<T, Select::Tuple>) {
                return lower_tuple(l, s, in_aggregate);
            } else if constexpr (SameAs<T, Select::Negation>) {
                return lower_negation(l, s, in_aggregate);
            } else if constexpr (SameAs<T, Select::Arithmetic>) {
                return lower_arithmetic(l, s, in_aggregate);
            } else if constexpr (SameAs<T, Select::Hint>) {
                return lower_hint(l, s, in_aggregate);
            } else {
                static_assert(SameAs<T, Select::Element>, "missing Select::Selector variant");
                return lower_element(l, s, in_aggregate);
            }
        });
    }

    static LowerResult lower_selector(SelectionLowering& l, const Select::Selector& selector, bool in_aggregate) {
        LowerResult lowered = lower_unparenthesized(l, selector, in_aggregate);
        if (lowered) {
            lowered->label = parenthesized(move(lowered->label), selector.parentheses);
        }
        return lowered;
    }

    static Optional<AutoString8> lower_clauses(SelectionLowering& l, const Select::SelectClause& select) {
        ProjectionPlan& projection  = l.projection;
        auto            push_output = [&](Lowered output, const Optional<AutoString8>& alias) {
            push_back(projection.outputs, output.node);
            push_back(projection.columns, engine::ResultColumn{
                                                         .name = alias ? *alias : move(output.label),
                                                         .type = projection.nodes[output.node].type,
                                          });
        };
        for (const auto& clause : select.clauses) {
            LowerResult output = lower_selector(l, clause.column, false);
            if (!output) {
                return move(output.error());
            }
            // @note alone, `(x)` could be the tuple of `x`
            if (clause.column.parentheses > 0) {
                return "Cannot infer type for term "_as + output->label + " in selection clause (try using a cast to force a type)";
            }
            push_output(move(*output), clause.as);
        }
        if (select.clauses.length == 0) {
            for (U64 ci : l.tbl.select_star_col_indices) {
                push_output(move(*push_node(l, SelectNode{.value = SelectNode::Column{ci}, .type = l.tbl.cols[ci].type}, l.tbl.cols[ci].name)), {});
            }
        }
        return {};
    }

    Expected<Optional<ProjectionPlan>, AutoString8> plan_projection(const Select::SelectClause& select, const schema::Table& tbl) {
        ProjectionPlan        projection;
        SelectionLowering     lowering{.tbl = tbl, .ctx = nullptr, .projection = projection};
        Optional<AutoString8> error = lower_clauses(lowering, select);
        if (lowering.needs_values) {
            return Optional<ProjectionPlan>{};
        }
        if (error) {
            return Unexpected<AutoString8>{move(*error)};
        }
        return Optional<ProjectionPlan>{move(projection)};
    }

    Expected<ProjectionPlan, AutoString8> bind_projection(const Select::SelectClause& select, const schema::Table& tbl, const EvalContext& ctx) {
        ProjectionPlan    projection;
        SelectionLowering lowering{.tbl = tbl, .ctx = &ctx, .projection = projection};
        if (Optional<AutoString8> error = lower_clauses(lowering, select)) {
            return Unexpected<AutoString8>{move(*error)};
        }
        return projection;
    }
}
