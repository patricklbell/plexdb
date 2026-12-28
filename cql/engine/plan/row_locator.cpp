module cql.engine.plan.row_locator;

import plexdb.dynamic.tagged_union;
import plexdb.os;
import plexdb.sort;
import plexdb.tagged_union;

import cql.column_types;
import cql.engine.storage.key;
import cql.language.column_value;
import cql.language.statements;
import cql.language.types;

using namespace cql::column_types;
using namespace cql::engine;

namespace cql::planner {
    // ========================================================================
    // key restrictions
    // ========================================================================
    // what WHERE says of one key column
    struct KeyRestriction {
        U64  relation = 0; // the one that fixes the column
        bool equal    = false;
        bool in       = false;
        bool in_one   = false; // IN a list the query writes with one value
        bool compared = false; // by <, <=, > or >=
        bool contains = false; // CONTAINS or CONTAINS KEY
    };

    static bool is_fixed(const KeyRestriction& r) {
        return r.equal || r.in;
    }

    static bool is_restricted(const KeyRestriction& r) {
        return is_fixed(r) || r.compared || r.contains;
    }

    struct KeyRestrictions {
        DynamicArray<KeyRestriction> partition;
        DynamicArray<KeyRestriction> clustering;
    };

    // whether the relation compares whole columns, rather than their token or an entry of a map
    static bool compares_columns(const PlannedRelation& r) {
        return type_matches_tag<WhereClause::ColumnExpressionRelation>(r.relation->value) || type_matches_tag<WhereClause::TupleExpressionRelation>(r.relation->value);
    }

    // how many values or tuples the query writes in an IN list; none for `IN ?`
    static U64 written_values(const PlannedRelation& r) {
        if (type_matches_tag<WhereClause::TupleExpressionRelation>(r.relation->value)) {
            const auto& tuples = get<WhereClause::TupleExpressionRelation>(r.relation->value);
            return tuples.values_bound_as_list ? 0 : tuples.values.length;
        }
        const Term& list = get<WhereClause::ColumnExpressionRelation>(r.relation->value).value;
        return type_matches_tag<TupleLiteral>(list.value) ? get<TupleLiteral>(list.value).elements.length : 0;
    }

    static Optional<U64> position_in(const DynamicArray<U64>& key, U64 ci) {
        for (U64 position = 0; position < key.length; position++) {
            if (key[position] == ci) {
                return position;
            }
        }
        return {};
    }

    static KeyRestrictions key_restrictions(const DynamicArray<PlannedRelation>& relations, const schema::Table& tbl) {
        KeyRestrictions keys;
        resize(keys.partition, tbl.partition_key_col_indices.length);
        resize(keys.clustering, tbl.clustering_key_col_indices.length);
        for (U64 i = 0; i < relations.length; i++) {
            const PlannedRelation& r        = relations[i];
            const bool             is_tuple = r.columns.length > 1;
            if (!compares_columns(r)) {
                continue;
            }
            // @note an inequality on several columns bounds the first of them
            for (U64 c = 0; c < (is_inequality(r.op) ? 1 : r.columns.length); c++) {
                Optional<U64> partition  = position_in(tbl.partition_key_col_indices, r.columns[c]);
                Optional<U64> clustering = position_in(tbl.clustering_key_col_indices, r.columns[c]);
                if (!partition && !clustering) {
                    continue;
                }
                KeyRestriction& key    = partition ? keys.partition[*partition] : keys.clustering[*clustering];
                const bool      in_one = r.op == Operator::in && written_values(r) == 1;
                if (r.op == Operator::eq || r.op == Operator::in) {
                    key.relation = i;
                    key.equal    = r.op == Operator::eq || (in_one && is_tuple);
                    key.in       = !key.equal;
                    key.in_one   = key.in && in_one;
                }
                key.compared |= is_inequality(r.op);
                key.contains |= r.op == Operator::contains || r.op == Operator::contains_key;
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

    // the relations that fix the first `n` columns, in key order
    static DynamicArray<U64> fixing_relations(const DynamicArray<KeyRestriction>& key, U64 n) {
        DynamicArray<U64> relations;
        for (U64 i = 0; i < n; i++) {
            if (!contains(relations, key[i].relation)) {
                push_back(relations, key[i].relation);
            }
        }
        return relations;
    }

    // ========================================================================
    // keys
    // ========================================================================
    // every combination of a tuple of each of `relations`, joined in their order. The last varies
    // fastest
    static ValueTuples value_combinations(const DynamicArray<U64>& relations, const DynamicArray<ValueTuples>& values) {
        ValueTuples combinations;
        push_back(combinations, ValueTuple{});
        for (U64 relation : relations) {
            ValueTuples extended;
            reserve(extended, combinations.length * values[relation].length);
            for (const ValueTuple& combination : combinations) {
                for (const ValueTuple& tuple : values[relation]) {
                    ValueTuple& longer = push_back(extended, combination);
                    for (const ColumnValue& value : tuple) {
                        push_back(longer, value);
                    }
                }
            }
            combinations = move(extended);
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
    static DynamicArray<DynamicArray<U8>> fixed_partitions(const RowPlan& plan, const DynamicArray<ValueTuples>& values, const schema::Table& tbl) {
        DynamicArray<DynamicArray<U8>> partitions;
        for (const ValueTuple& key_values : value_combinations(plan.partition, values)) {
            push_back(partitions, key::encode_partition_key_columns(tbl, key_values));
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
    static KeyBounds clustering_range(
        const ValueTuple& prefix, DynamicArray<U8> encoded, const RowPlan& plan, const DynamicArray<ValueTuples>& values,
        const schema::Table& tbl
    ) {
        KeyBounds bounds;
        if (prefix.length > 0) {
            bounds             = exactly(move(encoded));
            bounds.is_equality = prefix.length == tbl.clustering_key_col_indices.length;
        }
        for (U64 slice : plan.slices) {
            const PlannedRelation& r     = plan.relations[slice];
            ValueTuple             bound = prefix;
            for (const ColumnValue& value : values[slice][0]) {
                push_back(bound, value);
            }
            // @note a descending column's keys are stored in reverse, so its bounds swap ends
            bool descending = tbl.cols[r.columns[0]].clustering_order == Sort::DESC;
            bool greater    = r.op == Operator::gt || r.op == Operator::ge;
            bool inclusive  = r.op == Operator::ge || r.op == Operator::le;
            if (greater != descending) {
                bounds.begin           = key::encode_clustering_prefix(tbl, bound);
                bounds.has_begin       = true;
                bounds.begin_inclusive = inclusive;
            } else {
                bounds.end           = key::encode_clustering_prefix(tbl, bound);
                bounds.has_end       = true;
                bounds.end_inclusive = inclusive;
            }
        }
        return bounds;
    }

    // one range for each distinct combination of the leading fixed columns, in stored order
    static DynamicArray<KeyBounds> clustering_ranges(const RowPlan& plan, const DynamicArray<ValueTuples>& values, const schema::Table& tbl) {
        ValueTuples                    prefixes = value_combinations(plan.clustering, values);
        DynamicArray<DynamicArray<U8>> encoded;
        DynamicArray<U64>              order;
        for (U64 i = 0; i < prefixes.length; i++) {
            push_back(encoded, key::encode_clustering_prefix(tbl, prefixes[i]));
            push_back(order, i);
        }
        const bool sorts = prefixes.length > 1 && comparable(encoded);
        if (sorts) {
            sort::sort<U64, U64>(order, [&](U64 a, U64 b) {
                return key::compare_clustering(tbl, encoded[a], encoded[b]) == Ordering::Less;
            });
        }
        DynamicArray<KeyBounds> ranges;
        for (U64 i = 0; i < order.length; i++) {
            // @note compared by value, so equal decimals of different scales name one row
            bool repeated = i > 0 && sorts && key::compare_clustering(tbl, encoded[order[i]], encoded[order[i - 1]]) == Ordering::Equal;
            if (!repeated) {
                push_back(ranges, clustering_range(prefixes[order[i]], encoded[order[i]], plan, values, tbl));
            }
        }
        return ranges;
    }

    // ========================================================================
    // row plan
    // ========================================================================
    // Whether every row of the fixed partitions and the clustering ranges passes `r`. False for
    // anything they do not express: a SELECT filters by it, and an UPDATE or DELETE fails.
    static bool is_located(const PlannedRelation& r, const KeyRestrictions& keys, const schema::Table& tbl) {
        if (!compares_columns(r)) {
            return false;
        }
        const bool equality = r.op == Operator::eq || r.op == Operator::in;
        if (position_in(tbl.partition_key_col_indices, r.columns[0])) {
            return equality && all_fixed(keys.partition);
        }
        const U64     fixed    = fixed_prefix_length(keys.clustering);
        Optional<U64> position = position_in(tbl.clustering_key_col_indices, r.columns[0]);
        if (!position) {
            return false;
        }
        return equality ? *position + r.columns.length <= fixed : is_inequality(r.op) && *position == fixed && is_contiguous(*position, r.columns.length, tbl);
    }

    static RowPlan plan_rows(DynamicArray<PlannedRelation> relations, const KeyRestrictions& keys, const schema::Table& tbl) {
        const U64 fixed = fixed_prefix_length(keys.clustering);
        RowPlan   plan{
              .relations            = move(relations),
              .partition            = all_fixed(keys.partition) ? fixing_relations(keys.partition, keys.partition.length) : DynamicArray<U64>{},
              .clustering           = fixing_relations(keys.clustering, fixed),
              .slices               = {},
              .filters              = {},
              .index                = {},
              .names_rows           = fixed == keys.clustering.length,
              .restricts_clustering = count_restricted(keys.clustering) > 0,
              .lists_partitions     = any_in(keys.partition),
              .lists_clustering     = any_in(keys.clustering),
        };
        for (U64 i = 0; i < plan.relations.length; i++) {
            const PlannedRelation& r = plan.relations[i];
            if (!is_located(r, keys, tbl)) {
                push_back(plan.filters, i);
            } else if (is_inequality(r.op)) {
                push_back(plan.slices, i);
            }
        }
        return plan;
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

    // the index that answers `r`, or null
    static const schema::Index* answering_index(const PlannedRelation& r, const schema::Table& tbl) {
        const U64 ci = r.columns[0];
        if (type_matches_tag<WhereClause::SubscriptedRelation>(r.relation->value)) {
            bool basic = type::as_basic(r.compared[0].type) && type::as_basic(r.compared[1].type);
            return r.op == Operator::eq && basic ? schema::find_index(tbl, ci, schema::IndexKind::Entries) : nullptr;
        }
        if (!type_matches_tag<WhereClause::ColumnExpressionRelation>(r.relation->value)) {
            return nullptr;
        }
        switch (r.op) {
            case Operator::eq:
                return whole_value_index(tbl, ci);
            case Operator::contains:
                return schema::find_index(tbl, ci, schema::IndexKind::Values);
            case Operator::contains_key:
                return schema::find_index(tbl, ci, schema::IndexKind::Keys);
            default:
                return nullptr;
        }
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
    static bool filters_clustering(const RowPlan& plan, const KeyRestrictions& keys, const schema::Table& tbl, bool by_clustering_index) {
        bool partition_fixed = plan.partition.length > 0;
        U64  restricted      = count_restricted(keys.clustering);
        if (restricted == 0) {
            return false;
        }
        if (by_clustering_index) {
            bool index_on_clustering = plan.index && tbl.cols[plan.index->index->col_idx].key_kind == schema::KeyKind::ClusteringKey;
            return (restricted > 1 && !selects_clustering_slice(keys.clustering)) || (!partition_fixed && !index_on_clustering);
        }
        return !partition_fixed;
    }

    static U64 columns_fixed_to_one_value(const DynamicArray<KeyRestriction>& clustering) {
        U64 n = 0;
        while (n < clustering.length && (clustering[n].equal || clustering[n].in_one)) {
            n++;
        }
        return n;
    }

    SelectedRows plan_selected_rows(DynamicArray<PlannedRelation> relations, const schema::Table& tbl) {
        KeyRestrictions keys = key_restrictions(relations, tbl);
        SelectedRows    rows{.plan = plan_rows(move(relations), keys, tbl)};
        RowPlan&        plan            = rows.plan;
        const bool      partition_fixed = plan.partition.length > 0;

        // restrictions on two indexed columns outside the primary key: one is answered by its index
        // and the other filtered
        bool two_indexed_columns = false;
        for (U64 i = 0; i < plan.relations.length; i++) {
            const PlannedRelation& r        = plan.relations[i];
            const schema::Column&  col      = tbl.cols[r.columns[0]];
            const schema::Index*   index    = answering_index(r, tbl);
            const bool             is_entry = type_matches_tag<WhereClause::SubscriptedRelation>(r.relation->value);
            if (is_entry || (compares_columns(r) && col.key_kind == schema::KeyKind::None)) {
                // @note only an equality is known to match few rows of a second index
                bool answered = index != nullptr && (!plan.index || (r.op == Operator::eq && !is_entry));
                two_indexed_columns |= answered && plan.index && plan.index->index->col_idx != r.columns[0];
                rows.needs_allow_filtering |= !answered;
            } else if (r.op != Operator::eq) {
                bool is_contains = r.op == Operator::contains || r.op == Operator::contains_key;
                rows.needs_allow_filtering |= is_contains || (compares_columns(r) && is_inequality(r.op) && col.key_kind == schema::KeyKind::PartitionKey);
                index = nullptr;
            }
            if (index != nullptr && !plan.index) {
                plan.index = IndexLookup{.index = index, .relation = i};
            }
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

        rows.needs_allow_filtering |= filters_clustering(plan, keys, tbl, by_clustering_index);
        rows.needs_allow_filtering |= two_indexed_columns && !partition_fixed;
        rows.needs_allow_filtering |= !partition_fixed && !plan.index && count_restricted(keys.partition) > 0;
        for (U64 i = 0; i < keys.partition.length && !partition_fixed; i++) {
            rows.needs_allow_filtering |= keys.partition[i].equal && whole_value_index(tbl, tbl.partition_key_col_indices[i]) == nullptr;
        }
        rows.fixed_clustering_columns = columns_fixed_to_one_value(keys.clustering);

        if (partition_fixed) {
            plan.index = {};
        }
        // @note an index lookup reads rows outside the clustering ranges
        if (plan.index) {
            clear(plan.filters);
            for (U64 i = 0; i < plan.relations.length; i++) {
                push_back(plan.filters, i);
            }
        }
        return rows;
    }

    Expected<RowPlan, AutoString8> plan_mutated_rows(DynamicArray<PlannedRelation> relations, const schema::Table& tbl) {
        auto fail = [](AutoString8 message) {
            return Unexpected<AutoString8>{move(message)};
        };
        KeyRestrictions keys              = key_restrictions(relations, tbl);
        U64             partition_columns = fixed_prefix_length(keys.partition);
        if (partition_columns < keys.partition.length) {
            return fail("Some partition key parts are missing: "_as + tbl.cols[tbl.partition_key_col_indices[partition_columns]].name);
        }
        if (Optional<AutoString8> error = clustering_order_error(keys, tbl)) {
            return fail(move(*error));
        }
        for (const PlannedRelation& r : relations) {
            if (is_inequality(r.op) && !is_contiguous(*position_in(tbl.clustering_key_col_indices, r.columns[0]), r.columns.length, tbl)) {
                return fail("Multi-column slices over columns with different clustering orders are not supported in modification statements"_as);
            }
        }
        RowPlan plan = plan_rows(move(relations), keys, tbl);
        if (plan.filters.length > 0) {
            return fail("Restrictions in modification statements must select whole ranges of the primary key"_as);
        }
        return plan;
    }

    // ========================================================================
    // binding
    // ========================================================================
    static bool holds(const ValueTuple& tuple, auto&& matches) {
        for (const ColumnValue& value : tuple) {
            if (matches(value)) {
                return true;
            }
        }
        return false;
    }

    IndexUse index_use(const RowPlan& plan, const DynamicArray<ValueTuples>& values) {
        if (!plan.index) {
            return IndexUse::None;
        }
        const ValueTuple& looked_up = values[plan.index->relation][0];
        if (holds(looked_up, [](const ColumnValue& v) { return type_matches_tag<Null>(v); })) {
            return IndexUse::NullValue;
        }
        bool empty = holds(looked_up, [](const ColumnValue& v) { return type_matches_tag<Empty>(v); });
        return empty ? IndexUse::None : IndexUse::Lookup;
    }

    RowLocator bind_locator(const RowPlan& plan, const DynamicArray<ValueTuples>& values, const schema::Table& tbl) {
        RowLocator locator{.partitions = {}, .clustering = clustering_ranges(plan, values, tbl), .index_key_prefix = {}};
        if (plan.partition.length > 0) {
            locator.partitions = fixed_partitions(plan, values, tbl);
        }
        if (index_use(plan, values) == IndexUse::Lookup) {
            const PlannedRelation& r     = plan.relations[plan.index->relation];
            const ValueTuple&      value = values[plan.index->relation][0];
            locator.index                = plan.index->index;
            locator.index_key_prefix     = value.length == 1 ? key::encode_index_prefix(value[0], r.compared[0].type)
                                                             : key::encode_index_prefix_entries(value[0], r.compared[0].type, value[1], r.compared[1].type);
        }
        return locator;
    }
}
