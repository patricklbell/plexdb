module cql.engine.plan.row_locator;

import plexdb.dynamic.tagged_union;
import plexdb.os;
import plexdb.sort;
import plexdb.tagged_union;

import cql.column_types;
import cql.engine.plan.where_checks;
import cql.engine.storage.io;
import cql.engine.storage.key;
import cql.language.column_value;
import cql.language.types;

using namespace cql::column_types;
using namespace cql::engine;

namespace cql::planner {
    using ColumnRelation = WhereClause::ColumnExpressionRelation;
    using TupleRelation  = WhereClause::TupleExpressionRelation;

    // ========================================================================
    // key restrictions
    // ========================================================================
    // what WHERE says of one key column
    struct KeyRestriction {
        Optional<Evaluated>     equal;
        DynamicArray<Evaluated> in_values;
        bool                    in            = false;
        bool                    in_bound_list = false; // `IN ?`
        bool                    in_tuple      = false; // the values are in KeyRestrictions::clustering_tuples
        bool                    compared      = false; // by <, <=, >, >= or !=
        bool                    contains      = false; // CONTAINS or CONTAINS KEY
    };

    static bool is_fixed(const KeyRestriction& r) {
        return r.equal || r.in;
    }

    static bool is_restricted(const KeyRestriction& r) {
        return is_fixed(r) || r.compared || r.contains;
    }

    // `(a, b) IN ((1, 2), (3, 4))`: the values of consecutive columns from `first`
    struct TupleIn {
        U64                                   first;
        DynamicArray<DynamicArray<Evaluated>> values;
    };

    // `(a, b) > (1, 2)`, or one column compared with one value
    struct Slice {
        U64                     first;
        Operator                op;
        DynamicArray<Evaluated> values;
    };

    struct KeyRestrictions {
        DynamicArray<KeyRestriction> partition;
        DynamicArray<KeyRestriction> clustering;
        DynamicArray<TupleIn>        clustering_tuples;
        DynamicArray<Slice>          clustering_slices;
    };

    static DynamicArray<Evaluated> in_list_values(const Evaluated& list, const EvalContext& ctx) {
        DynamicArray<Evaluated> values;
        visit(list.value, [&](const auto& v) {
            using T = RemoveCVRef<decltype(v)>;
            if constexpr (SameAs<T, ListOrVectorLiteral> || SameAs<T, TupleLiteral>) {
                for (const Term& element : v.elements) {
                    Evaluated value = evaluate(element, ctx);
                    if (!is_null(value)) {
                        push_back(values, move(value));
                    }
                }
            }
        });
        return values;
    }

    static void add_key_restriction(KeyRestriction& key, const ColumnRelation& r, const EvalContext& ctx) {
        assert_true(!is_fixed(key), "where_checks allows an equality or IN alone on a column");
        Evaluated value = evaluate(r.value, ctx);
        if (r.operator_ == Operator::eq) {
            key.equal = move(value);
        } else if (r.operator_ == Operator::in) {
            key.in = true;
            // @note a list written in the query parses as a tuple; one bound to a marker is a list
            key.in_bound_list = !type_matches_tag<TupleLiteral>(r.value.value);
            key.in_values     = in_list_values(value, ctx);
        } else if (r.operator_ == Operator::contains || r.operator_ == Operator::contains_key) {
            key.contains = true;
        } else {
            key.compared = true;
        }
    }

    static void add_tuple_in(KeyRestrictions& keys, const TupleRelation& r, U64 first, const EvalContext& ctx) {
        TupleIn tuples{.first = first, .values = {}};
        for (const Term& value : r.values) {
            DynamicArray<Evaluated> row;
            if (type_matches_tag<TupleLiteral>(value.value)) {
                for (const Term& element : get<TupleLiteral>(value.value).elements) {
                    push_back(row, evaluate(element, ctx));
                }
            } else {
                push_back(row, evaluate(value, ctx));
            }
            push_back(tuples.values, move(row));
        }
        // one tuple written in the query is an equality
        bool equality = tuples.values.length == 1 && !r.values_bound_as_list;
        for (U64 i = 0; i < r.columns.length; i++) {
            KeyRestriction& key = keys.clustering[first + i];
            if (equality) {
                key.equal = tuples.values[0][i];
            } else {
                key.in       = true;
                key.in_tuple = true;
            }
        }
        if (!equality) {
            push_back(keys.clustering_tuples, move(tuples));
        }
    }

    static void add_tuple_restriction(KeyRestrictions& keys, const TupleRelation& r, const schema::Table& tbl, const EvalContext& ctx) {
        U64 first = *key_position(tbl, tbl.clustering_key_col_indices, r.columns[0].identifier);
        if (r.operator_ == Operator::in) {
            add_tuple_in(keys, r, first, ctx);
            return;
        }
        Slice slice{.first = first, .op = r.operator_, .values = {}};
        for (U64 i = 0; i < r.columns.length; i++) {
            Evaluated value = evaluate(tuple_value_at(r, i), ctx);
            if (r.operator_ == Operator::eq) {
                keys.clustering[first + i].equal = value;
            }
            push_back(slice.values, move(value));
        }
        if (r.operator_ != Operator::eq) {
            keys.clustering[first].compared = true;
        }
        if (is_inequality(r.operator_)) {
            push_back(keys.clustering_slices, move(slice));
        }
    }

    static KeyRestrictions key_restrictions(const WhereClause& where, const schema::Table& tbl, const EvalContext& ctx) {
        KeyRestrictions keys;
        resize(keys.partition, tbl.partition_key_col_indices.length);
        resize(keys.clustering, tbl.clustering_key_col_indices.length);
        for (const auto& relation : where.relations) {
            if (type_matches_tag<TupleRelation>(relation.value)) {
                add_tuple_restriction(keys, get<TupleRelation>(relation.value), tbl, ctx);
            }
            if (!type_matches_tag<ColumnRelation>(relation.value)) {
                continue;
            }
            const auto& r = get<ColumnRelation>(relation.value);
            if (Optional<U64> position = key_position(tbl, tbl.partition_key_col_indices, r.column.identifier)) {
                add_key_restriction(keys.partition[*position], r, ctx);
            } else if (Optional<U64> position = key_position(tbl, tbl.clustering_key_col_indices, r.column.identifier)) {
                add_key_restriction(keys.clustering[*position], r, ctx);
                if (is_inequality(r.operator_)) {
                    Slice slice{.first = *position, .op = r.operator_, .values = {}};
                    push_back(slice.values, evaluate(r.value, ctx));
                    push_back(keys.clustering_slices, move(slice));
                }
            }
        }
        return keys;
    }

    static U64 count_restricted(const DynamicArray<KeyRestriction>& key) {
        U64 count = 0;
        for (const KeyRestriction& r : key) {
            count += is_restricted(r);
        }
        return count;
    }

    static bool all_fixed(const DynamicArray<KeyRestriction>& key) {
        for (const KeyRestriction& r : key) {
            if (!is_fixed(r)) {
                return false;
            }
        }
        return true;
    }

    // how many columns, from the first, are fixed
    static U64 fixed_prefix_length(const DynamicArray<KeyRestriction>& key) {
        U64 n = 0;
        while (n < key.length && is_fixed(key[n])) {
            n++;
        }
        return n;
    }

    static bool any_in(const DynamicArray<KeyRestriction>& key) {
        for (const KeyRestriction& r : key) {
            if (r.in) {
                return true;
            }
        }
        return false;
    }

    // every combination of values the first `n` columns, all of them fixed, may take. The last
    // column varies fastest
    static DynamicArray<DynamicArray<Evaluated>> value_combinations(
        const DynamicArray<KeyRestriction>& key, const DynamicArray<TupleIn>& tuples, U64 n
    ) {
        DynamicArray<DynamicArray<Evaluated>> combinations;
        push_back(combinations, DynamicArray<Evaluated>{});
        for (U64 i = 0; i < n;) {
            DynamicArray<DynamicArray<Evaluated>> choices;
            if (key[i].in_tuple) {
                for (const TupleIn& tuple : tuples) {
                    if (tuple.first == i) {
                        choices = tuple.values;
                    }
                }
            } else {
                const DynamicArray<Evaluated>& values = key[i].in_values;
                for (U64 v = 0; v < (key[i].equal ? 1 : values.length); v++) {
                    push_back(choices, DynamicArray<Evaluated>{});
                    push_back(choices[v], key[i].equal ? *key[i].equal : values[v]);
                }
            }
            DynamicArray<DynamicArray<Evaluated>> extended;
            for (const auto& combination : combinations) {
                for (const auto& choice : choices) {
                    DynamicArray<Evaluated> longer = combination;
                    for (U64 c = 0; c < choice.length && i + c < n; c++) {
                        push_back(longer, choice[c]);
                    }
                    push_back(extended, move(longer));
                }
            }
            combinations = move(extended);
            if (combinations.length == 0) {
                return combinations;
            }
            i = combinations[0].length;
        }
        return combinations;
    }

    // whether every key is short enough to compare
    // @note a statement naming a longer key fails, whatever the order of its keys
    static bool comparable(const DynamicArray<DynamicArray<U8>>& keys) {
        for (const DynamicArray<U8>& key : keys) {
            if (key.length > MAX_U16) {
                return false;
            }
        }
        return true;
    }

    static bool bytes_less(const DynamicArray<U8>& a, const DynamicArray<U8>& b) {
        int order = os::memory_compare(a.ptr, b.ptr, min(a.length, b.length));
        return order != 0 ? order < 0 : a.length < b.length;
    }

    // the partitions of a fully fixed partition key, each once, ordered by their key values as
    // Cassandra returns them, rather than by token or by the order of an IN list
    static DynamicArray<DynamicArray<U8>> fixed_partitions(const KeyRestrictions& keys, const schema::Table& tbl) {
        DynamicArray<DynamicArray<U8>> partitions;
        for (const auto& values : value_combinations(keys.partition, {}, keys.partition.length)) {
            push_back(partitions, key::encode_partition_key_from_evals(tbl, values));
        }
        if (partitions.length < 2 || !comparable(partitions)) {
            return partitions;
        }
        struct Named {
            DynamicArray<U8>          key;
            DynamicArray<ColumnValue> values;
        };
        DynamicArray<Named> named;
        reserve(named, partitions.length);
        for (DynamicArray<U8>& partition : partitions) {
            DynamicArray<ColumnValue> values = key::decode_partition_key(tbl, partition);
            push_back(named, Named{.key = move(partition), .values = move(values)});
        }
        // @note values that compare equal may be different partitions, such as the decimals 1.0 and 1.00
        sort::sort<Named, U64>(named, [&tbl](const Named& a, const Named& b) {
            for (U64 i = 0; i < a.values.length; i++) {
                if (S32 order = compare_typed_values(a.values[i], b.values[i], tbl.cols[tbl.partition_key_col_indices[i]].type); order != 0) {
                    return order < 0;
                }
            }
            return bytes_less(a.key, b.key);
        });
        clear(partitions);
        for (Named& partition : named) {
            if (partitions.length == 0 || partitions[partitions.length - 1] != partition.key) {
                push_back(partitions, move(partition.key));
            }
        }
        return partitions;
    }

    // ========================================================================
    // clustering ranges
    // ========================================================================
    // whether the clustering keys within a slice of `count` columns from `first` lie next to each
    // other
    static bool is_contiguous(U64 first, U64 count, const schema::Table& tbl) {
        for (U64 i = 1; i < count; i++) {
            if (tbl.cols[tbl.clustering_key_col_indices[first + i]].clustering_order != tbl.cols[tbl.clustering_key_col_indices[first]].clustering_order) {
                return false;
            }
        }
        return true;
    }

    // the clustering keys that start with `prefix` and lie within the slices of the column after
    // it
    static KeyBounds clustering_range(const DynamicArray<Evaluated>& prefix, const DynamicArray<Slice>& slices, const schema::Table& tbl) {
        KeyBounds bounds;
        if (prefix.length > 0) {
            bounds             = exactly(key::encode_clustering_prefix(tbl, prefix));
            bounds.is_equality = prefix.length == tbl.clustering_key_col_indices.length;
        }
        for (const Slice& slice : slices) {
            if (slice.first != prefix.length || !is_contiguous(slice.first, slice.values.length, tbl)) {
                continue;
            }
            DynamicArray<Evaluated> values = prefix;
            for (const Evaluated& value : slice.values) {
                push_back(values, value);
            }
            // @note a descending column's keys are stored in reverse, so its bounds swap ends
            bool descending = tbl.cols[tbl.clustering_key_col_indices[slice.first]].clustering_order == Sort::DESC;
            bool greater    = slice.op == Operator::gt || slice.op == Operator::ge;
            bool inclusive  = slice.op == Operator::ge || slice.op == Operator::le;
            if (greater != descending) {
                bounds.begin           = key::encode_clustering_prefix(tbl, values);
                bounds.has_begin       = true;
                bounds.begin_inclusive = inclusive;
            } else {
                bounds.end           = key::encode_clustering_prefix(tbl, values);
                bounds.has_end       = true;
                bounds.end_inclusive = inclusive;
            }
        }
        return bounds;
    }

    // one range for each distinct combination of the leading fixed columns, in stored order
    static DynamicArray<KeyBounds> clustering_ranges(const KeyRestrictions& keys, const schema::Table& tbl) {
        DynamicArray<DynamicArray<Evaluated>> prefixes = value_combinations(keys.clustering, keys.clustering_tuples, fixed_prefix_length(keys.clustering));
        DynamicArray<DynamicArray<U8>>        encoded;
        DynamicArray<U64>                     order;
        for (U64 i = 0; i < prefixes.length; i++) {
            push_back(encoded, key::encode_clustering_prefix(tbl, prefixes[i]));
            push_back(order, i);
        }
        if (comparable(encoded)) {
            sort::sort<U64, U64>(order, [&](U64 a, U64 b) {
                return key::compare_clustering(tbl, encoded[a], encoded[b]) == Ordering::Less;
            });
        }
        DynamicArray<KeyBounds> ranges;
        for (U64 i = 0; i < order.length; i++) {
            // @note compared by value, so equal decimals of different scales name one row
            bool repeated = i > 0 && comparable(encoded) && key::compare_clustering(tbl, encoded[order[i - 1]], encoded[order[i]]) == Ordering::Equal;
            if (!repeated) {
                push_back(ranges, clustering_range(prefixes[order[i]], keys.clustering_slices, tbl));
            }
        }
        return ranges;
    }

    // Whether every row of the fixed partitions and clustering_ranges() passes `relation`. False for
    // anything they do not express: a SELECT filters by it, and an UPDATE or DELETE fails.
    static bool is_located(const WhereClause::Relation& relation, const KeyRestrictions& keys, const schema::Table& tbl) {
        const U64 fixed = fixed_prefix_length(keys.clustering);
        if (type_matches_tag<TupleRelation>(relation.value)) {
            const auto& r     = get<TupleRelation>(relation.value);
            const U64   first = *key_position(tbl, tbl.clustering_key_col_indices, r.columns[0].identifier);
            if (r.operator_ == Operator::eq || r.operator_ == Operator::in) {
                return first + r.columns.length <= fixed;
            }
            return is_inequality(r.operator_) && first == fixed && is_contiguous(first, r.columns.length, tbl);
        }
        if (!type_matches_tag<ColumnRelation>(relation.value)) {
            return false;
        }
        const auto& r        = get<ColumnRelation>(relation.value);
        const bool  equality = r.operator_ == Operator::eq || r.operator_ == Operator::in;
        if (key_position(tbl, tbl.partition_key_col_indices, r.column.identifier)) {
            return equality && all_fixed(keys.partition);
        }
        Optional<U64> position = key_position(tbl, tbl.clustering_key_col_indices, r.column.identifier);
        return position && ((equality && *position < fixed) || (is_inequality(r.operator_) && *position == fixed));
    }

    // Cassandra restricts a clustering column only when each one before it is fixed
    static Optional<AutoString8> clustering_order_error(const KeyRestrictions& keys, const schema::Table& tbl) {
        U64 fixed = fixed_prefix_length(keys.clustering);
        for (U64 i = fixed + 1; i < keys.clustering.length; i++) {
            // @note CONTAINS filters, which needs the columns before it only to be no slice
            if (!is_restricted(keys.clustering[i]) || (keys.clustering[i].contains && !keys.clustering[fixed].compared)) {
                continue;
            }
            const AutoString8& name      = tbl.cols[tbl.clustering_key_col_indices[i]].name;
            const AutoString8& preceding = tbl.cols[tbl.clustering_key_col_indices[fixed]].name;
            if (keys.clustering[fixed].compared) {
                return "Clustering column \""_as + name + "\" cannot be restricted (preceding column \"" + preceding + "\" is restricted by a non-EQ relation)";
            }
            return "PRIMARY KEY column \""_as + name + "\" cannot be restricted as preceding column \"" + preceding + "\" is not restricted";
        }
        return {};
    }

    // ========================================================================
    // indexes
    // ========================================================================
    static const schema::Index* whole_value_index(const schema::Table& tbl, U64 ci) {
        for (const schema::Index& index : tbl.indexes) {
            if (index.col_idx == ci && schema::indexes_whole_value(tbl.cols[ci].type, index.kind)) {
                return &index;
            }
        }
        return nullptr;
    }

    // one index answers a query: the first that a restriction can use
    static void use_index(RowLocator& locator, const schema::Index& index, DynamicArray<U8> prefix) {
        if (!locator.index_col_idx) {
            locator.index_col_idx    = index.col_idx;
            locator.index_kind       = index.kind;
            locator.index_key_prefix = move(prefix);
        }
    }

    static void use_equality_index(RowLocator& locator, const schema::Table& tbl, U64 ci, const Evaluated& value) {
        const schema::Index* index = whole_value_index(tbl, ci);
        // @note an empty value is not indexed
        bool empty = type_matches_tag<ColumnValue>(value.value) && type_matches_tag<Empty>(get<ColumnValue>(value.value));
        if (index != nullptr && !is_null(value) && !empty) {
            use_index(locator, *index, key::encode_index_prefix(value, tbl.cols[ci].type));
        }
    }

    // uses an index for a restriction on a column outside the primary key; false when none answers
    // it
    static bool use_column_index(RowLocator& locator, const ColumnRelation& r, const schema::Table& tbl, const EvalContext& ctx) {
        U64       ci    = *schema::find_column(tbl, r.column.identifier);
        Evaluated value = evaluate(r.value, ctx);
        if (is_null(value)) {
            return false;
        }
        if (r.operator_ == Operator::eq) {
            use_equality_index(locator, tbl, ci, value);
            return whole_value_index(tbl, ci) != nullptr;
        }
        if (locator.index_col_idx || (r.operator_ != Operator::contains && r.operator_ != Operator::contains_key)) {
            return false;
        }
        bool                 keys  = r.operator_ == Operator::contains_key;
        const schema::Index* index = schema::find_index(tbl, ci, keys ? schema::IndexKind::Keys : schema::IndexKind::Values);
        if (index != nullptr) {
            use_index(locator, *index, key::encode_index_prefix(value, *type::contained_type(tbl.cols[ci].type, keys)));
        }
        return index != nullptr;
    }

    static bool use_entry_index(
        RowLocator& locator, const WhereClause::SubscriptedRelation& r, const schema::Table& tbl, const EvalContext& ctx
    ) {
        U64                  ci    = *schema::find_column(tbl, r.column.identifier);
        const schema::Index* index = schema::find_index(tbl, ci, schema::IndexKind::Entries);
        if (r.operator_ != Operator::eq || index == nullptr || locator.index_col_idx) {
            return false;
        }
        const auto&           map        = get<type::Map>(tbl.cols[ci].type.value);
        Optional<type::Basic> key_type   = type::as_basic(map.key);
        Optional<type::Basic> value_type = type::as_basic(map.value);
        Evaluated             key        = evaluate(r.subscript, ctx);
        Evaluated             value      = evaluate(r.value, ctx);
        if (!key_type || !value_type || is_null(key) || is_null(value)) {
            return false;
        }
        use_index(locator, *index, key::encode_index_prefix_entries(key, *key_type, value, *value_type));
        return true;
    }

    // ========================================================================
    // rows to read
    // ========================================================================
    // whether the clustering restrictions select one slice of a partition
    static bool selects_clustering_slice(const DynamicArray<KeyRestriction>& clustering) {
        U64 fixed = fixed_prefix_length(clustering);
        for (U64 i = fixed + 1; i < clustering.length; i++) {
            if (is_restricted(clustering[i])) {
                return false;
            }
        }
        return true;
    }

    // whether clustering restrictions make a query read rows it does not return
    static bool filters_clustering(
        const SelectedRows& rows, const KeyRestrictions& keys, const schema::Table& tbl, bool by_clustering_index
    ) {
        const RowLocator& locator         = rows.locator;
        bool              partition_fixed = locator.partitions.has_value();
        U64               restricted      = count_restricted(keys.clustering);
        if (restricted == 0) {
            return false;
        }
        if (by_clustering_index) {
            bool index_on_clustering = locator.index_col_idx && tbl.cols[*locator.index_col_idx].key_kind == schema::KeyKind::ClusteringKey;
            return (restricted > 1 && !selects_clustering_slice(keys.clustering)) || (!partition_fixed && !index_on_clustering);
        }
        return !partition_fixed;
    }

    static U64 columns_fixed_to_one_value(const DynamicArray<KeyRestriction>& clustering) {
        U64 n = 0;
        while (n < clustering.length && (clustering[n].equal || (clustering[n].in_values.length == 1 && !clustering[n].in_bound_list))) {
            n++;
        }
        return n;
    }

    SelectedRows select_rows(const WhereClause& where, const schema::Table& tbl, const EvalContext& ctx) {
        SelectedRows    rows;
        KeyRestrictions keys = key_restrictions(where, tbl, ctx);

        // restrictions on two indexed columns outside the primary key: one is answered by its index
        // and the other filtered
        bool two_indexed_columns = false;
        for (const auto& relation : where.relations) {
            visit(relation.value, [&](const auto& r) {
                using T = RemoveCVRef<decltype(r)>;
                if constexpr (SameAs<T, ColumnRelation>) {
                    U64                   ci  = *schema::find_column(tbl, r.column.identifier);
                    const schema::Column& col = tbl.cols[ci];
                    if (col.key_kind == schema::KeyKind::None) {
                        Optional<U64> other = rows.locator.index_col_idx;
                        bool          found = use_column_index(rows.locator, r, tbl, ctx);
                        two_indexed_columns |= found && other && *other != ci;
                        rows.needs_allow_filtering |= !found;
                        return;
                    }
                    if (r.operator_ == Operator::eq) {
                        use_equality_index(rows.locator, tbl, ci, evaluate(r.value, ctx));
                    }
                    bool compared = r.operator_ != Operator::eq && r.operator_ != Operator::in;
                    bool contains = r.operator_ == Operator::contains || r.operator_ == Operator::contains_key;
                    rows.needs_allow_filtering |= contains || (compared && col.key_kind == schema::KeyKind::PartitionKey);
                } else if constexpr (SameAs<T, WhereClause::SubscriptedRelation>) {
                    rows.needs_allow_filtering |= !use_entry_index(rows.locator, r, tbl, ctx);
                }
            });
        }

        if (all_fixed(keys.partition)) {
            rows.locator.partitions = fixed_partitions(keys, tbl);
        }
        rows.locator.clustering = clustering_ranges(keys, tbl);

        // @note an equality on an indexed clustering column is answered by its index, whatever the
        // columns before it
        bool by_clustering_index = false;
        for (U64 i = 0; i < keys.clustering.length; i++) {
            by_clustering_index |= keys.clustering[i].equal && whole_value_index(tbl, tbl.clustering_key_col_indices[i]) != nullptr;
        }
        if (!by_clustering_index) {
            rows.clustering_error = clustering_order_error(keys, tbl);
        }

        RowLocator& locator         = rows.locator;
        bool        partition_fixed = locator.partitions.has_value();
        rows.needs_allow_filtering |= filters_clustering(rows, keys, tbl, by_clustering_index);
        rows.needs_allow_filtering |= two_indexed_columns && !partition_fixed;
        rows.needs_allow_filtering |= !partition_fixed && !locator.index_col_idx && count_restricted(keys.partition) > 0;
        for (U64 i = 0; i < keys.partition.length && !partition_fixed; i++) {
            rows.needs_allow_filtering |= keys.partition[i].equal && whole_value_index(tbl, tbl.partition_key_col_indices[i]) == nullptr;
        }
        rows.fixed_clustering_columns = columns_fixed_to_one_value(keys.clustering);

        if (partition_fixed) {
            locator.index_col_idx    = {};
            locator.index_key_prefix = {};
        }
        // @note an index lookup reads rows outside the clustering ranges
        for (const auto& relation : where.relations) {
            if (locator.index_col_idx || !is_located(relation, keys, tbl)) {
                push_back(rows.predicates, relation);
            }
        }
        return rows;
    }

    // ========================================================================
    // rows to write
    // ========================================================================
    Expected<MutatedRows, AutoString8> mutated_rows(const WhereClause& where, const schema::Table& tbl, const EvalContext& ctx) {
        KeyRestrictions keys              = key_restrictions(where, tbl, ctx);
        U64             partition_columns = fixed_prefix_length(keys.partition);
        if (partition_columns < keys.partition.length) {
            return Unexpected<AutoString8>{"Some partition key parts are missing: "_as + tbl.cols[tbl.partition_key_col_indices[partition_columns]].name};
        }
        if (Optional<AutoString8> error = clustering_order_error(keys, tbl)) {
            return Unexpected<AutoString8>{move(*error)};
        }
        for (const Slice& slice : keys.clustering_slices) {
            if (!is_contiguous(slice.first, slice.values.length, tbl)) {
                return Unexpected<AutoString8>{"Multi-column slices over columns with different clustering orders are not supported in modification statements"_as};
            }
        }
        for (const auto& relation : where.relations) {
            if (!is_located(relation, keys, tbl)) {
                return Unexpected<AutoString8>{"Restrictions in modification statements must select whole ranges of the primary key"_as};
            }
        }
        return MutatedRows{
            .partitions           = fixed_partitions(keys, tbl),
            .clustering           = clustering_ranges(keys, tbl),
            .restricts_clustering = count_restricted(keys.clustering) > 0,
            .lists_partitions     = any_in(keys.partition),
            .lists_clustering     = any_in(keys.clustering),
        };
    }
}
