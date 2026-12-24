module cql.engine.plan.selection;

import plexdb.dynamic.tagged_union;

import cql.engine.storage.io;
import cql.language.column_value;

namespace cql::planner {
    struct SelectionLowering {
        const schema::Table& tbl;
        const EvalContext&   ctx;
        ProjectionPlan&      projection;
    };

    // A selector's root node, and its name as Cassandra labels a result column.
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
        Optional<ColumnValue> value = io::resolve_evaluated(evaluate(term, l.ctx), type, l.ctx);
        if (!value) {
            return fail(AutoString8("Invalid term in selection clause for type ") + to_str(type));
        }
        AutoString8 label = to_str(*value, type);
        return push_node(l, SelectNode{.value = SelectNode::Constant{move(*value)}, .type = type}, move(label));
    }

    // A term's type is its type hint's or its constant's.
    static LowerResult lower_term(SelectionLowering& l, const Term& term) {
        Optional<type::Basic> type  = outer_type_hint_basic(term);
        Evaluated             value = evaluate(term, l.ctx);
        if (!type && type_matches_tag<Literal>(value.value)) {
            type = functions::preferred_type(get<Literal>(value.value));
        }
        if (!type) {
            return fail(AutoString8("Cannot infer type for term in selection clause (try using a cast to force a type)"));
        }
        return lower_typed_term(l, term, type::create_basic(*type));
    }

    static LowerResult lower_column(SelectionLowering& l, const ColumnName& name) {
        Optional<U64> ci = schema::find_column(l.tbl, name.identifier);
        if (!ci) {
            return fail(AutoString8("Undefined column name ") + name.identifier);
        }
        const schema::Column& col = l.tbl.cols[*ci];
        return push_node(l, SelectNode{.value = SelectNode::Column{*ci}, .type = col.type}, col.name);
    }

    static LowerResult lower_count(SelectionLowering& l, bool in_aggregate) {
        if (in_aggregate) {
            return fail(AutoString8("aggregate functions cannot be used as arguments of aggregate functions"));
        }
        l.projection.is_aggregate = true;
        SelectNode::AggregateCall count{.kind = functions::Aggregate::CountRows, .slot = l.projection.aggregate_slots++, .arg = {}};
        return push_node(l, SelectNode{.value = move(count), .type = type::create_basic(type::Basic::bigint)}, AutoString8("count"));
    }

    // ttl(...) and writetime(...) take a column outside the primary key.
    static LowerResult lower_cell_meta(SelectionLowering& l, const Select::Function& fn, SelectNode::Meta meta) {
        bool    is_ttl = meta == SelectNode::Meta::Ttl;
        String8 name   = is_ttl ? "ttl" : "writetime";
        if (fn.arguments.length != 1 || !type_matches_tag<ColumnName>(fn.arguments[0].value)) {
            return fail(AutoString8(name) + " requires a single column argument");
        }
        const AutoString8& argument = get<ColumnName>(fn.arguments[0].value).identifier;
        Optional<U64>      ci       = schema::find_column(l.tbl, argument);
        if (!ci) {
            return fail(AutoString8("Undefined column name ") + argument);
        }
        const schema::Column& col = l.tbl.cols[*ci];
        if (col.key_kind != schema::KeyKind::None) {
            return fail(AutoString8("Cannot use selection function ") + name + " on PRIMARY KEY part " + argument);
        }
        if (type::is_collection(col.type)) {
            return fail(AutoString8("Cannot use selection function ") + name + " on collection column " + argument);
        }
        type::Type type = type::create_basic(is_ttl ? type::Basic::int_ : type::Basic::bigint);
        return push_node(l, SelectNode{
                                .value = SelectNode::CellMeta{.col_idx = *ci, .meta = meta},
                                  .type = move(type)
        },
                         AutoString8(name) + "(" + col.name + ")");
    }

    // token(...) takes the partition key columns, in order.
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
                return fail(AutoString8("Invalid arguments to function 'token': arguments must be partition key column references"));
            }
            const ColumnName& name = get<ColumnName>(fn.arguments[i].value);
            Optional<U64>     ci   = schema::find_column(l.tbl, name.identifier);
            if (!ci) {
                return fail(AutoString8("Invalid arguments to function 'token': name ") + name.identifier + " doesn't exist");
            }
            if (*ci != key[i]) {
                return fail(AutoString8("Type error: ") + name.identifier + " cannot be passed as argument " + to_str(i) + " of function system.token of type " + to_str(type));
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

    static bool is_count_of_constant(const Select::Function& fn, String8 name, const EvalContext& ctx) {
        if (name != "count" || fn.arguments.length != 1 || !type_matches_tag<Term>(fn.arguments[0].value)) {
            return false;
        }
        Evaluated argument = evaluate(get<Term>(fn.arguments[0].value), ctx);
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
                const Evaluated&      value = push_back(constants, evaluate(term, l.ctx));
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
            push_back(args, functions::Argument{.type = l.projection.nodes[lowered[i]->node].type, .literal = nullptr, .text = lowered[i]->label});
        }
        auto resolved = functions::resolve(name, args, &l.tbl);
        if (!resolved) {
            return fail(move(resolved.error()));
        }
        AutoString8       label = AutoString8("system.") + resolved->name + "(";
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
            return fail(AutoString8("aggregate functions cannot be used as arguments of aggregate functions"));
        }
        if (is_count_of_constant(fn, name, l.ctx)) {
            return lower_count(l, in_aggregate);
        }
        if (!functions::is_known(name)) {
            return fail(starts_with(name, "similarity_") ? AutoString8(UNSUPPORTED_VECTOR_SEARCH) : AutoString8("Unknown function ") + fn.function_name);
        }
        if (name == "fromjson" || name == "system.fromjson") {
            return fail(AutoString8("fromJson() cannot be used in the selection clause of a SELECT statement"));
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
        AutoString8 label = AutoString8("cast(") + base->label + " as " + to_str(to) + ")";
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
            return fail(AutoString8("Invalid field selection: ") + base->label + " of type " + to_str(type) + " is not a user type");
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
            return fail(AutoString8("Element selection is only allowed on sets and maps, but ") + base->label + " is a list");
        }
        if (!type::is_collection(collection)) {
            return fail(AutoString8("Invalid element selection: ") + base->label + " is of type " + to_str(collection) + " is not a collection");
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
            label += from->label;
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
            label += to->label;
        }
        return push_node(l, SelectNode{.value = move(node), .type = element.slice ? collection : value}, label + "]");
    }

    static LowerResult lower_selector(SelectionLowering& l, const Select::Selector& selector, bool in_aggregate) {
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
            } else {
                static_assert(SameAs<T, Select::Element>, "missing Select::Selector variant");
                return lower_element(l, s, in_aggregate);
            }
        });
    }

    Expected<ProjectionPlan, AutoString8> plan_projection(const Select::SelectClause& select, const schema::Table& tbl, const EvalContext& ctx) {
        ProjectionPlan    projection;
        SelectionLowering lowering{.tbl = tbl, .ctx = ctx, .projection = projection};
        auto              push_output = [&](Lowered output) {
            push_back(projection.outputs, output.node);
            push_back(projection.labels, move(output.label));
        };
        for (const auto& clause : select.clauses) {
            LowerResult output = lower_selector(lowering, clause.column, false);
            if (!output) {
                return Unexpected<AutoString8>{move(output.error())};
            }
            push_output(move(*output));
        }
        if (select.clauses.length == 0) {
            for (U64 ci : tbl.select_star_col_indices) {
                push_output(move(*push_node(lowering, SelectNode{.value = SelectNode::Column{ci}, .type = tbl.cols[ci].type}, tbl.cols[ci].name)));
            }
        }
        return projection;
    }
}
