#include <catch2/catch_test_macros.hpp>

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.sort;
import plexdb.tagged_union;

import cql.engine;
import cql.language.statements;
import cql.prepared;
import cql.test.engine_helpers;
import plexdb.test.sim_io;

using namespace plexdb;
using namespace cql;
using namespace cql::test;

// Model test: random WHERE clauses over a table whose rows are known. A SELECT returns exactly the
// rows that pass, in clustering order, whole or paged, and a DELETE removes exactly those. Values
// written in the query, bound one by one and bound as whole lists all mean the same.
namespace {
    constexpr U64  CLUSTERING_COLUMNS          = 3;
    constexpr U64  PARTITIONS                  = 3;
    constexpr S64  VALUES                      = 3; // of each clustering column, from 0
    constexpr char COLUMNS[CLUSTERING_COLUMNS] = {'a', 'b', 'c'};

    struct Row {
        S64 partition;
        S64 clustering[CLUSTERING_COLUMNS];
    };

    enum class Comparison : U8 {
        In, // or an equality, of one value
        Less,
        LessEqual,
        Greater,
        GreaterEqual,
    };

    // `width` consecutive columns from `first`, compared with one or, for In, any of the values
    struct Restriction {
        U64                                          first;
        U64                                          width;
        Comparison                                   comparison;
        bool                                         equality; // written with `=`
        DynamicArray<Array<S64, CLUSTERING_COLUMNS>> values;
    };

    // how a query gives its values
    enum class Binding : U8 {
        Written,
        Values, // a marker for each
        Lists,  // a marker for each tuple, and for the whole list of an IN
    };

    AutoString8 value_text(S64 value, Binding binding, DynamicArray<Term>& bound) {
        if (binding == Binding::Written) {
            return to_str(value);
        }
        push_back(bound, Term{.value = Literal{value}});
        return "?"_as;
    }

    Term tuple_term(const Array<S64, CLUSTERING_COLUMNS>& values, U64 width) {
        TupleLiteral tuple;
        for (U64 i = 0; i < width; i++) {
            push_back(tuple.elements, Term{.value = Literal{values[i]}});
        }
        return width > 1 ? Term{.value = move(tuple)} : move(tuple.elements[0]);
    }

    AutoString8 tuple_text(const Array<S64, CLUSTERING_COLUMNS>& values, U64 width, Binding binding, DynamicArray<Term>& bound) {
        if (binding == Binding::Lists) {
            push_back(bound, tuple_term(values, width));
            return "?"_as;
        }
        AutoString8 out = value_text(values[0], binding, bound);
        for (U64 i = 1; i < width; i++) {
            out = out + ", " + value_text(values[i], binding, bound);
        }
        return width > 1 ? "("_as + out + ")" : out;
    }

    String8 comparison_text(const Restriction& r) {
        switch (r.comparison) {
            case Comparison::In:
                return r.equality ? "=" : "IN";
            case Comparison::Less:
                return "<";
            case Comparison::LessEqual:
                return "<=";
            case Comparison::Greater:
                return ">";
            case Comparison::GreaterEqual:
                return ">=";
        }
        return "";
    }

    AutoString8 text_of(const Restriction& r, Binding binding, DynamicArray<Term>& bound) {
        AutoString8 columns = r.width > 1 ? "("_as : ""_as;
        for (U64 i = 0; i < r.width; i++) {
            columns = columns + (i > 0 ? ", " : "") + String8(&COLUMNS[r.first + i], 1);
        }
        columns   = columns + (r.width > 1 ? ") " : " ") + comparison_text(r) + " ";
        bool list = r.comparison == Comparison::In && !r.equality;
        if (list && binding == Binding::Lists) {
            ListOrVectorLiteral values;
            for (const auto& value : r.values) {
                push_back(values.elements, tuple_term(value, r.width));
            }
            push_back(bound, Term{.value = move(values)});
            return columns + "?";
        }
        AutoString8 values;
        for (U64 i = 0; i < r.values.length; i++) {
            values = values + (i > 0 ? ", " : "") + tuple_text(r.values[i], r.width, binding, bound);
        }
        return columns + (list ? "(" : "") + values + (list ? ")" : "");
    }

    AutoString8 where_text(const DynamicArray<S64>& partitions, const DynamicArray<Restriction>& restrictions, Binding binding, DynamicArray<Term>& bound) {
        AutoString8 where = partitions.length == 1 ? "k = "_as : "k IN ("_as;
        for (U64 i = 0; i < partitions.length; i++) {
            where += (i > 0 ? ", "_as : ""_as) + value_text(partitions[i], binding, bound);
        }
        where += partitions.length == 1 ? "" : ")";
        for (const Restriction& r : restrictions) {
            where += " AND "_as + text_of(r, binding, bound);
        }
        return where;
    }

    S64 compare(const Row& row, const Restriction& r, const Array<S64, CLUSTERING_COLUMNS>& values) {
        S64 order = 0;
        for (U64 i = 0; i < r.width && order == 0; i++) {
            order = row.clustering[r.first + i] - values[i];
        }
        return order;
    }

    bool passes(const Row& row, const Restriction& r) {
        switch (r.comparison) {
            case Comparison::In:
                for (const auto& values : r.values) {
                    if (compare(row, r, values) == 0) {
                        return true;
                    }
                }
                return false;
            case Comparison::Less:
                return compare(row, r, r.values[0]) < 0;
            case Comparison::LessEqual:
                return compare(row, r, r.values[0]) <= 0;
            case Comparison::Greater:
                return compare(row, r, r.values[0]) > 0;
            case Comparison::GreaterEqual:
                return compare(row, r, r.values[0]) >= 0;
        }
        return false;
    }

    Restriction random_restriction(SimRng& rng, U64 first, U64 width, Comparison comparison, bool equality, U64 value_count) {
        Restriction r{.first = first, .width = width, .comparison = comparison, .equality = equality, .values = {}};
        for (U64 i = 0; i < value_count; i++) {
            Array<S64, CLUSTERING_COLUMNS> values{};
            for (U64 c = 0; c < width; c++) {
                values[c] = S64(below(rng, U64(VALUES) + 1));
            }
            push_back(r.values, values);
        }
        return r;
    }

    // equalities and INs of leading columns, then up to one slice; sometimes with a gap
    DynamicArray<Restriction> random_restrictions(SimRng& rng) {
        DynamicArray<Restriction> out;
        U64                       column = 0;
        while (column < CLUSTERING_COLUMNS && below(rng, 5) != 0) {
            U64 columns_left = CLUSTERING_COLUMNS - column;
            if (below(rng, 3) == 0) {
                bool below_bound = below(rng, 2) == 0;
                bool above_bound = !below_bound || below(rng, 2) == 0;
                if (below_bound) {
                    push_back(out, random_restriction(rng, column, 1 + below(rng, columns_left), below(rng, 2) == 0 ? Comparison::Less : Comparison::LessEqual, false, 1));
                }
                if (above_bound) {
                    push_back(out, random_restriction(rng, column, 1 + below(rng, columns_left), below(rng, 2) == 0 ? Comparison::Greater : Comparison::GreaterEqual, false, 1));
                }
                break;
            }
            U64  width    = below(rng, 3) == 0 ? 1 + below(rng, columns_left) : 1;
            bool equality = below(rng, 2) == 0;
            U64  count    = equality ? 1 : below(rng, 4) + U64(width > 1);
            push_back(out, random_restriction(rng, column, width, Comparison::In, equality, count));
            column += width;
        }
        if (out.length > 1 && below(rng, 6) == 0) {
            out[below(rng, out.length - 1)] = out[out.length - 1];
            pop_back(out);
        }
        return out;
    }

    AutoString8 row_text(const Row& row) {
        AutoString8 out = to_str(row.partition);
        for (S64 value : row.clustering) {
            out = out + ", " + to_str(value);
        }
        return out;
    }

    // every row, partitions by key and rows in clustering order
    DynamicArray<Row> all_rows(const bool (&descending)[CLUSTERING_COLUMNS]) {
        DynamicArray<Row> rows;
        for (S64 k = 0; k < S64(PARTITIONS); k++) {
            for (S64 a = 0; a < VALUES; a++) {
                for (S64 b = 0; b < VALUES; b++) {
                    for (S64 c = 0; c < VALUES; c++) {
                        push_back(rows, Row{
                                            .partition = k, .clustering = {a, b, c}
                        });
                    }
                }
            }
        }
        sort::sort<Row, U64>(rows, [&](const Row& x, const Row& y) {
            S64 order = x.partition - y.partition;
            for (U64 i = 0; i < CLUSTERING_COLUMNS && order == 0; i++) {
                S64 difference = x.clustering[i] - y.clustering[i];
                order          = descending[i] ? -difference : difference;
            }
            return order < 0;
        });
        return rows;
    }

    void insert_rows(Database& d, const DynamicArray<Row>& rows) {
        AutoString8 batch = "BEGIN UNLOGGED BATCH "_as;
        for (const Row& row : rows) {
            batch += "INSERT INTO ks.t (k, a, b, c, v) VALUES ("_as + row_text(row) + ", 1); ";
        }
        exec(d, batch + "APPLY BATCH;");
    }

    // the partitions and rows that pass, joined as `select_text` joins them
    AutoString8 expected_text(
        const DynamicArray<Row>& rows, const DynamicArray<S64>& partitions, const DynamicArray<Restriction>& restrictions,
        bool selected, bool reversed
    ) {
        AutoString8 out;
        auto        add = [&](const Row& row) {
            bool pass = contains(partitions, row.partition);
            for (const Restriction& r : restrictions) {
                pass = pass && passes(row, r);
            }
            if (pass == selected) {
                out += (out.length > 0 ? " | "_as : ""_as) + row_text(row);
            }
        };
        for (U64 k = 0; k < PARTITIONS; k++) {
            U64 in_partition = rows.length / PARTITIONS;
            for (U64 i = 0; i < in_partition; i++) {
                add(rows[k * in_partition + (reversed ? in_partition - 1 - i : i)]);
            }
        }
        return out;
    }
}

TEST_CASE("random restrictions select, page and delete the rows that pass them", "[cql.engine][restrictions][random]") {
    for (U64 orders = 0; orders < 8; orders++) {
        const bool        descending[CLUSTERING_COLUMNS] = {(orders & 1) != 0, (orders & 2) != 0, (orders & 4) != 0};
        DynamicArray<Row> rows                           = all_rows(descending);
        AutoString8       clustering_order;
        AutoString8       reverse_order;
        for (U64 i = 0; i < CLUSTERING_COLUMNS; i++) {
            AutoString8 column = (i > 0 ? ", "_as : ""_as) + String8(&COLUMNS[i], 1);
            clustering_order += column + (descending[i] ? " DESC" : " ASC");
            reverse_order += column + (descending[i] ? " ASC" : " DESC");
        }

        Database d;
        create_keyspace(d);
        exec(d, "CREATE TABLE ks.t (k int, a int, b int, c int, s int static, v int, PRIMARY KEY (k, a, b, c)) WITH CLUSTERING ORDER BY ("_as + clustering_order + ");");
        insert_rows(d, rows);
        exec(d, "UPDATE ks.t SET s = 1 WHERE k = 1;");
        exec(d, "UPDATE ks.t SET s = 1 WHERE k = 100;"); // a partition of a static row alone

        prepared::PreparedCache cache;

        SimRng rng{.state = 0x9E3779B97F4A7C15 + orders};
        U64    selected = 0;
        U64    deleted  = 0;
        for (U64 round = 0; round < 50; round++) {
            DynamicArray<Restriction> restrictions = random_restrictions(rng);
            DynamicArray<S64>         partitions;
            U64                       partition_count = 1 + below(rng, PARTITIONS);
            for (U64 i = 0; i < partition_count; i++) {
                push_back(partitions, S64(below(rng, PARTITIONS)));
            }
            DynamicArray<Term> none;
            AutoString8        where = where_text(partitions, restrictions, Binding::Written, none);

            bool        filtering = below(rng, 2) == 0;
            bool        reversed  = partition_count == 1 && below(rng, 2) == 0;
            AutoString8 after     = (reversed ? " ORDER BY "_as + reverse_order : ""_as) + (filtering ? " ALLOW FILTERING;" : ";");
            AutoString8 query     = "SELECT k, a, b, c FROM ks.t WHERE "_as + where + after;
            Binding     binding   = below(rng, 2) == 0 ? Binding::Values : Binding::Lists;
            INFO("seed " << orders << ", round " << round << ": " << query);
            {
                DynamicArray<Term>      bound;
                AutoString8             prepared = "SELECT k, a, b, c FROM ks.t WHERE "_as + where_text(partitions, restrictions, binding, bound) + after;
                CollectedRows           found;
                engine::ExecutionResult result = run_prepared(d, cache, prepared, bound, collect_rows(found));
                INFO(prepared);
                REQUIRE(succeeded(result) == succeeded(run(d, query, discard_rows())));
                if (succeeded(result)) {
                    CHECK(join(found.rows, " | ") == expected_text(rows, partitions, restrictions, true, reversed));
                }
            }
            // @note a gap or an unsupported slice is refused, which other tests cover
            if (succeeded(run(d, query, discard_rows()))) {
                selected++;
                AutoString8 expected = expected_text(rows, partitions, restrictions, true, reversed);
                CHECK(select_text(d, query) == expected);
                CHECK(join(select_pages(d, query, 1 + below(rng, 5)).rows, " | ") == expected);
            }
            DynamicArray<Term> bound;
            AutoString8        deletion = "DELETE FROM ks.t WHERE "_as + where_text(partitions, restrictions, below(rng, 2) == 0 ? Binding::Written : binding, bound) + ";";
            if (below(rng, 3) == 0 && succeeded(run_prepared(d, cache, deletion, bound, discard_rows()))) {
                deleted++;
                CHECK(select_text(d, "SELECT k, a, b, c FROM ks.t WHERE k IN (0, 1, 2) AND a >= 0;") == expected_text(rows, partitions, restrictions, false, false));
                exec(d, "UPDATE ks.t SET s = 1 WHERE k = 1;");
                insert_rows(d, rows);
            }
        }
        CHECK(selected > 15);
        CHECK(deleted > 3);
    }
}

TEST_CASE("restricting the clustering key of every partition reads each of its ranges", "[cql.engine][restrictions]") {
    Database d;
    create_keyspace(d);
    exec(d, "CREATE TABLE ks.t (k int, c int, s int static, v int, PRIMARY KEY (k, c));");
    for (S64 k = 0; k < 6; k++) {
        exec(d, "UPDATE ks.t SET s = 1 WHERE k = "_as + to_str(k) + ";");
        for (S64 c = 0; c < k; c++) {
            exec(d, "INSERT INTO ks.t (k, c, v) VALUES ("_as + to_str(k) + ", " + to_str(c) + ", 1);");
        }
    }
    CollectedRows rows = select(d, "SELECT k, c FROM ks.t WHERE c IN (3, 1, 3) ALLOW FILTERING;");
    CHECK(rows.rows.length == 6);
    for (U64 page_size : {1, 2, 5}) {
        CHECK(join(select_pages(d, "SELECT k, c FROM ks.t WHERE c IN (3, 1, 3) ALLOW FILTERING;", page_size).rows, " | ") == join(rows.rows, " | "));
    }
    CHECK(select_text(d, "SELECT k, c FROM ks.t WHERE c = 4 ALLOW FILTERING;") == "5, 4");
    CHECK(select(d, "SELECT k, c FROM ks.t WHERE c > 1 ALLOW FILTERING;").rows.length == 1 + 2 + 3);
    CHECK(select(d, "SELECT k, s FROM ks.t;").rows.length == 1 + 1 + 2 + 3 + 4 + 5);
}
