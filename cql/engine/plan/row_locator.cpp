module cql.engine.plan.row_locator;

import plexdb.dynamic.tagged_union;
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
        bool                    in_tuple      = false; // the values are in ClusteringRestrictions::tuples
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
        DynamicArray<KeyRestriction>        partition;
        DynamicArray<WhereClause::Relation> partition_equalities;
        DynamicArray<KeyRestriction>        clustering;
        DynamicArray<TupleIn>               clustering_tuples;
        DynamicArray<Slice>                 clustering_slices;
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
                if (r.operator_ == Operator::eq) {
                    push_back(keys.partition_equalities, relation);
                }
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

    static bool has_empty_in(const DynamicArray<KeyRestriction>& key) {
        for (const KeyRestriction& r : key) {
            if (r.in && !r.in_tuple && r.in_values.length == 0) {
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

    static void push_unique(DynamicArray<DynamicArray<U8>>& keys, DynamicArray<U8> key) {
        if (!contains(keys, key)) {
            push_back(keys, move(key));
        }
    }

    // the partitions of a fully fixed partition key, ordered by their key values as Cassandra
    // returns them, rather than by token or by the order of an IN list
    static DynamicArray<DynamicArray<U8>> fixed_partitions(const KeyRestrictions& keys, const schema::Table& tbl) {
        DynamicArray<DynamicArray<U8>> partitions;
        for (const auto& values : value_combinations(keys.partition, {}, keys.partition.length)) {
            push_unique(partitions, key::encode_partition_key_from_evals(tbl, values));
        }
        sort::sort<DynamicArray<U8>, U64>(partitions, [&tbl](const DynamicArray<U8>& a, const DynamicArray<U8>& b) {
            DynamicArray<ColumnValue> a_values = key::decode_partition_key(tbl, a);
            DynamicArray<ColumnValue> b_values = key::decode_partition_key(tbl, b);
            for (U64 i = 0; i < a_values.length && i < b_values.length; i++) {
                if (S32 order = compare_typed_values(a_values[i], b_values[i], tbl.cols[tbl.partition_key_col_indices[i]].type); order != 0) {
                    return order < 0;
                }
            }
            return false;
        });
        return partitions;
    }

    // ========================================================================
    // clustering ranges
    // ========================================================================
    static KeyBounds equal_to(DynamicArray<U8> key) {
        KeyBounds bounds;
        bounds.begin       = move(key);
        bounds.has_begin   = true;
        bounds.is_equality = true;
        return bounds;
    }

    // whether the clustering keys that pass `slice` lie next to each other
    static bool is_contiguous(const Slice& slice, const schema::Table& tbl) {
        for (U64 i = 1; i < slice.values.length; i++) {
            if (tbl.cols[tbl.clustering_key_col_indices[slice.first + i]].clustering_order != tbl.cols[tbl.clustering_key_col_indices[slice.first]].clustering_order) {
                return false;
            }
        }
        return true;
    }

    // the clustering keys that start with `prefix` and lie within the slices of the column after
    // it
    static KeyBounds clustering_range(const DynamicArray<Evaluated>& prefix, const DynamicArray<Slice>& slices, const schema::Table& tbl) {
        const U64 columns = tbl.clustering_key_col_indices.length;
        KeyBounds bounds;
        if (prefix.length > 0) {
            bounds.begin            = key::encode_clustering_prefix(tbl, prefix);
            bounds.has_begin        = true;
            bounds.begin_is_partial = true;
            bounds.end              = bounds.begin;
            bounds.has_end          = true;
            bounds.end_is_partial   = true;
        }
        for (const Slice& slice : slices) {
            if (slice.first != prefix.length || !is_contiguous(slice, tbl)) {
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
            bool partial    = values.length < columns;
            if (greater != descending) {
                bounds.begin            = key::encode_clustering_prefix(tbl, values);
                bounds.has_begin        = true;
                bounds.begin_inclusive  = inclusive;
                bounds.begin_is_partial = partial;
            } else {
                bounds.end            = key::encode_clustering_prefix(tbl, values);
                bounds.has_end        = true;
                bounds.end_inclusive  = inclusive;
                bounds.end_is_partial = partial;
            }
        }
        return bounds;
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
    static const schema::Index* find_index(const schema::Table& tbl, U64 ci, schema::IndexKind kind) {
        for (const schema::Index& index : tbl.indexes) {
            if (index.col_idx == ci && index.kind == kind) {
                return &index;
            }
        }
        return nullptr;
    }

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
        const schema::Index* index = find_index(tbl, ci, keys ? schema::IndexKind::Keys : schema::IndexKind::Values);
        if (index != nullptr) {
            use_index(locator, *index, key::encode_index_prefix(value, *type::contained_type(tbl.cols[ci].type, keys)));
        }
        return index != nullptr;
    }

    static bool use_entry_index(
        RowLocator& locator, const WhereClause::SubscriptedRelation& r, const schema::Table& tbl, const EvalContext& ctx
    ) {
        U64                  ci    = *schema::find_column(tbl, r.column.identifier);
        const schema::Index* index = find_index(tbl, ci, schema::IndexKind::Entries);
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
    static void locate_partitions(SelectedRows& rows, const KeyRestrictions& keys, const schema::Table& tbl) {
        KeyBounds& pk = rows.locator.pk;
        if (has_empty_in(keys.partition)) {
            pk.has_in = true;
            return;
        }
        if (all_fixed(keys.partition)) {
            DynamicArray<DynamicArray<U8>> partitions = fixed_partitions(keys, tbl);
            if (keys.partition_equalities.length == keys.partition.length) {
                pk = equal_to(move(partitions[0]));
                return;
            }
            pk.has_in    = true;
            pk.in_values = move(partitions);
        }
        for (const auto& relation : keys.partition_equalities) {
            push_back(rows.predicates, relation);
        }
    }

    static void locate_clustering(SelectedRows& rows, const KeyRestrictions& keys, const schema::Table& tbl) {
        const DynamicArray<KeyRestriction>& key = keys.clustering;
        KeyBounds&                          ck  = rows.locator.ck;
        if (has_empty_in(key)) {
            ck.has_in = true;
            return;
        }
        U64 equal = 0;
        while (equal < key.length && key[equal].equal) {
            equal++;
        }
        if (all_fixed(key) && any_in(key)) {
            ck.has_in = true;
            for (const auto& values : value_combinations(key, keys.clustering_tuples, key.length)) {
                push_unique(ck.in_values, key::encode_clustering(tbl, values));
            }
            return;
        }
        // @note after an IN the rows are not one range, so the rest is filtered
        DynamicArray<Evaluated> prefix = value_combinations(key, {}, equal)[0];
        ck                             = equal == key.length ? equal_to(key::encode_clustering(tbl, prefix)) : clustering_range(prefix, keys.clustering_slices, tbl);
    }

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
        bool              partition_fixed = locator.pk.is_equality || locator.pk.has_in;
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
                        push_back(rows.predicates, relation);
                        return;
                    }
                    if (r.operator_ == Operator::eq) {
                        use_equality_index(rows.locator, tbl, ci, evaluate(r.value, ctx));
                    }
                    bool compared = r.operator_ != Operator::eq && r.operator_ != Operator::in;
                    bool contains = r.operator_ == Operator::contains || r.operator_ == Operator::contains_key;
                    rows.needs_allow_filtering |= contains || (compared && col.key_kind == schema::KeyKind::PartitionKey);
                    if (col.key_kind == schema::KeyKind::PartitionKey && r.operator_ == Operator::eq) {
                        return;
                    }
                } else if constexpr (SameAs<T, WhereClause::SubscriptedRelation>) {
                    rows.needs_allow_filtering |= !use_entry_index(rows.locator, r, tbl, ctx);
                }
                push_back(rows.predicates, relation);
            });
        }

        locate_partitions(rows, keys, tbl);
        if (keys.clustering.length > 0) {
            locate_clustering(rows, keys, tbl);
        }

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
        bool        partition_fixed = locator.pk.is_equality || locator.pk.has_in;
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
        const U64 fixed = fixed_prefix_length(keys.clustering);
        for (const Slice& slice : keys.clustering_slices) {
            if (!is_contiguous(slice, tbl)) {
                return Unexpected<AutoString8>{"Multi-column slices over columns with different clustering orders are not supported in modification statements"_as};
            }
        }
        MutatedRows                    rows{.partitions = fixed_partitions(keys, tbl), .clustering = {}, .restricts_clustering = count_restricted(keys.clustering) > 0, .lists_partitions = any_in(keys.partition), .lists_clustering = any_in(keys.clustering)};
        DynamicArray<DynamicArray<U8>> seen;
        for (const auto& prefix : value_combinations(keys.clustering, keys.clustering_tuples, fixed)) {
            // @note a repeated IN value names the same range
            DynamicArray<U8> encoded = key::encode_clustering_prefix(tbl, prefix);
            if (contains(seen, encoded)) {
                continue;
            }
            push_back(
                rows.clustering,
                fixed > 0 && fixed == keys.clustering.length ? equal_to(encoded) : clustering_range(prefix, keys.clustering_slices, tbl)
            );
            push_back(seen, move(encoded));
        }
        return rows;
    }
}
