module cql.engine.plan.select_plan;

import plexdb.dynamic.tagged_union;
import plexdb.tagged_union;

import cql.column_types;
import cql.engine.plan.row_locator;
import cql.engine.plan.where_checks;
import cql.engine.storage.io;

using namespace cql::column_types;

namespace cql::planner {
    // SELECT DISTINCT returns one row per partition, so it selects only partition key and static
    // columns, and every partition key column when it reads a range of partitions.
    static Optional<AutoString8> distinct_selection_error(const Select::SelectClause& select, const schema::Table& tbl, bool key_range) {
        if (select.clauses.length == 0) {
            return {};
        }
        DynamicArray<bool> selected;
        resize(selected, tbl.cols.length);
        for (const auto& clause : select.clauses) {
            if (!type_matches_tag<ColumnName>(clause.column.value)) {
                continue;
            }
            const auto&   name = get<ColumnName>(clause.column.value);
            Optional<U64> ci   = schema::find_column(tbl, name.identifier);
            if (!ci) {
                continue;
            }
            if (tbl.cols[*ci].key_kind != schema::KeyKind::PartitionKey && !tbl.cols[*ci].is_static) {
                return AutoString8("SELECT DISTINCT queries must only request partition key columns and/or static columns (not ") + AutoString8(tbl.cols[*ci].name) + AutoString8(")");
            }
            selected[*ci] = true;
        }
        for (U64 ci : tbl.partition_key_col_indices) {
            if (key_range && !selected[ci]) {
                return AutoString8("SELECT DISTINCT queries must request all the partition key columns (missing ") + AutoString8(tbl.cols[ci].name) + AutoString8(")");
            }
        }
        return {};
    }

    // GROUP BY names primary key columns in their declared order, from the first, skipping only
    // columns WHERE fixes to one value, and covers the whole partition key.
    static Expected<DynamicArray<U64>, AutoString8> plan_group_by(const Select& stmt, const schema::Table& tbl) {
        DynamicArray<U64> key;
        for (U64 ci : tbl.partition_key_col_indices) {
            push_back(key, ci);
        }
        for (U64 ci : tbl.clustering_key_col_indices) {
            push_back(key, ci);
        }
        auto names = [&](const AutoString8& name, U64 ci) {
            Optional<U64> found = schema::find_column(tbl, name);
            return found && *found == ci;
        };
        auto fixed = [&](U64 ci) {
            if (!stmt.where) {
                return false;
            }
            for (const auto& rel : stmt.where->relations) {
                if (type_matches_tag<WhereClause::ColumnExpressionRelation>(rel.value)) {
                    const auto& r = get<WhereClause::ColumnExpressionRelation>(rel.value);
                    if (r.operator_ == Operator::eq && names(r.column.identifier, ci)) {
                        return true;
                    }
                } else if (type_matches_tag<WhereClause::TupleExpressionRelation>(rel.value)) {
                    const auto& r = get<WhereClause::TupleExpressionRelation>(rel.value);
                    for (const auto& c : r.columns) {
                        if (r.operator_ == Operator::eq && names(c.identifier, ci)) {
                            return true;
                        }
                    }
                }
            }
            return false;
        };
        U64 next = 0;
        for (const auto& column : stmt.group_by->columns) {
            Optional<U64> ci = schema::find_column(tbl, column.identifier);
            if (!ci) {
                return Unexpected<AutoString8>{AutoString8("Undefined column name ") + column.identifier};
            }
            if (tbl.cols[*ci].key_kind == schema::KeyKind::None) {
                return Unexpected<AutoString8>{AutoString8("Group by is currently only supported on the columns of the PRIMARY KEY, got ") + column.identifier};
            }
            while (next < key.length && key[next] != *ci && fixed(key[next])) {
                next++;
            }
            if (next == key.length || key[next] != *ci) {
                return Unexpected<AutoString8>{AutoString8("Group by currently only support groups of columns following their declared order in the PRIMARY KEY")};
            }
            next++;
        }
        if (next < tbl.partition_key_col_indices.length) {
            return Unexpected<AutoString8>{AutoString8("Group by is not supported on only a part of the partition key")};
        }
        if (stmt.transform && *stmt.transform == Select::Transform::UNIQUE && next > tbl.partition_key_col_indices.length) {
            return Unexpected<AutoString8>{AutoString8("Grouping on clustering columns is not allowed for SELECT DISTINCT queries")};
        }
        resize(key, next);
        return key;
    }

    static U64 longest_bound(const engine::KeyBounds& b) {
        U64 longest = max(b.begin.length, b.end.length);
        for (const auto& v : b.in_values) {
            longest = max(longest, v.length);
        }
        return longest;
    }

    // @note stored keys are addressed with 16-bit lengths, so a longer lookup key cannot be searched
    static Optional<AutoString8> oversized_lookup_error(const engine::RowLocator& locator, const schema::Table& tbl) {
        constexpr U64 limit      = io::MAX_CQL_KEY_VALUE_BYTES;
        bool          ck_indexed = false;
        for (const schema::Index& idx : tbl.indexes) {
            ck_indexed = ck_indexed || tbl.cols[idx.col_idx].key_kind == schema::KeyKind::ClusteringKey;
        }
        U64 pk_length = longest_bound(locator.pk);
        U64 ck_length = longest_bound(locator.ck);
        if (locator.index_key_prefix.length > limit || (ck_length > limit && ck_indexed)) {
            return AutoString8("Index expression values may not be larger than 64K");
        }
        if (max(pk_length, ck_length) > limit) {
            return AutoString8("Key length of ") + plexdb::to_str(S64(max(pk_length, ck_length))) + " is longer than maximum of " + plexdb::to_str(S64(limit));
        }
        return {};
    }

    // Whether ORDER BY reverses the table's clustering order, or why neither order is what it asks
    // for. It names consecutive clustering columns, the first of them with only columns fixed to one
    // value before it.
    static Expected<bool, AutoString8> reverses_clustering(const Select::OrderByClause& order_by, const SelectedRows& rows, const schema::Table& tbl) {
        const engine::KeyBounds& pk = rows.locator.pk;
        if (!pk.is_equality && !pk.has_in) {
            return Unexpected<AutoString8>{AutoString8("ORDER BY is only supported when the partition key is restricted by an EQ or an IN.")};
        }
        auto unsupported = [](const AutoString8& name) {
            return Unexpected<AutoString8>{AutoString8("Order by is currently only supported on the clustered columns of the PRIMARY KEY, got ") + name};
        };
        const DynamicArray<U64>& key   = tbl.clustering_key_col_indices;
        const AutoString8&       name  = order_by.columns[0].column.identifier;
        Optional<U64>            first = key_position(tbl, key, name);
        if (!first || *first > rows.fixed_clustering_columns) {
            return unsupported(name);
        }
        bool reversed = false;
        for (U64 i = 0; i < order_by.columns.length; i++) {
            const Select::ColumnOrderBy& column = order_by.columns[i];
            if (*first + i >= key.length || tbl.cols[key[*first + i]].name != column.column.identifier) {
                return unsupported(column.column.identifier);
            }
            bool opposite = column.sort != tbl.cols[key[*first + i]].clustering_order;
            if (i > 0 && opposite != reversed) {
                return Unexpected<AutoString8>{AutoString8("Unsupported order by relation")};
            }
            reversed = opposite;
        }
        return reversed;
    }

    static bool restricts_clustering_elements(const WhereClause& where, const schema::Table& tbl) {
        for (const auto& relation : where.relations) {
            if (type_matches_tag<WhereClause::ColumnExpressionRelation>(relation.value)) {
                const auto& r        = get<WhereClause::ColumnExpressionRelation>(relation.value);
                bool        contains = r.operator_ == Operator::contains || r.operator_ == Operator::contains_key;
                if (contains && tbl.cols[*schema::find_column(tbl, r.column.identifier)].key_kind == schema::KeyKind::ClusteringKey) {
                    return true;
                }
            }
        }
        return false;
    }

    static AutoString8 filtering_error(const WhereClause& where, const schema::Table& tbl) {
        if (restricts_clustering_elements(where, tbl)) {
            return AutoString8("Clustering column restrictions require the use of secondary indices or filtering for map-element restrictions and for the following operators: CONTAINS, CONTAINS KEY, LIKE, ANN");
        }
        return AutoString8("Cannot execute this query as it might involve data filtering and thus may have unpredictable performance. If you want to execute this query despite the performance unpredictability, use ALLOW FILTERING");
    }

    Expected<SelectPlan, AutoString8> plan_select(const Select& stmt, const schema::Table& tbl, const EvalContext& ctx) {
        auto fail = [](AutoString8 message) {
            return Unexpected<AutoString8>{move(message)};
        };
        SelectedRows rows;
        if (stmt.where) {
            if (Optional<AutoString8> error = select_where_error(stmt, tbl, ctx)) {
                return fail(move(*error));
            }
            rows = select_rows(*stmt.where, tbl, ctx);
            if (Optional<AutoString8> error = oversized_lookup_error(rows.locator, tbl)) {
                return fail(move(*error));
            }
        }
        if (stmt.transform && *stmt.transform == Select::Transform::UNIQUE) {
            bool key_range = !rows.locator.pk.is_equality && !rows.locator.pk.has_in;
            if (Optional<AutoString8> error = distinct_selection_error(stmt.select, tbl, key_range)) {
                return fail(move(*error));
            }
        }
        if (stmt.where && !stmt.allow_filtering) {
            if (rows.clustering_error) {
                return fail(move(*rows.clustering_error));
            }
            if (rows.needs_allow_filtering) {
                return fail(filtering_error(*stmt.where, tbl));
            }
        }

        SelectPlan plan;
        if (stmt.order_by) {
            auto reversed = reverses_clustering(*stmt.order_by, rows, tbl);
            if (!reversed) {
                return fail(move(reversed.error()));
            }
            rows.locator.reverse_clustering = *reversed;
        }
        if (stmt.group_by) {
            auto group_by = plan_group_by(stmt, tbl);
            if (!group_by) {
                return fail(move(group_by.error()));
            }
            plan.group_by = move(*group_by);
        }
        auto projection = plan_projection(stmt.select, tbl, ctx);
        if (!projection) {
            return fail(move(projection.error()));
        }
        plan.projection = move(*projection);
        plan.locator    = move(rows.locator);
        plan.predicates = move(rows.predicates);
        return plan;
    }
}
