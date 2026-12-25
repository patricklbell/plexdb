# PlexDB status

## CQL conformance

The tests are [Apache Cassandra](https://github.com/apache/cassandra)'s own unit tests. [ScyllaDB](https://github.com/scylladb/scylladb) translated them from Java to Python, and PlexDB runs [ScyllaDB's files](https://github.com/scylladb/scylladb/tree/02c631fa03c816a9fd581bbee330259668e821c6/test/cqlpy/cassandra_tests) unmodified. 17 of the 1634 tests are not in ScyllaDB's set and are [translated here](https://github.com/patricklbell/plexdb/tree/master/tools/cql/conformance_tests/local_tests). Results are from commit [`cf05c21`](https://github.com/patricklbell/plexdb/commit/cf05c215d1b9c1cfcb35222c04aca49056ac5e3e) ([CI log](https://github.com/patricklbell/plexdb/actions/runs/51803109904)).

| | Feature | Passed | Failed | Expected failures | Skipped |
|-|---------|-------:|-------:|------------------:|--------:|
| 🟢 | Queries, schema, types, indexes, transactions, roles | 842 | 0 | 89 | 0 |
| 🟠 | User-defined functions | 0 | 0 | 0 | 112 |
| 🟠 | Materialized views | 0 | 0 | 0 | 123 |
| 🟠 | Vector search | 1 | 0 | 0 | 66 |
| 🟠 | Cassandra 6 features | 0 | 0 | 0 | 295 |
| 🟠 | Compact storage | 0 | 0 | 0 | 101 |
| 🟠 | Other | 0 | 0 | 0 | 5 |

🟢 no failures · 🟠 some skipped · 🔴 some failed

Expected failures also fail on ScyllaDB.

## Performance

![PlexDB write 3,987 ops/s, p99 6.30 ms; PlexDB read 34,562 ops/s, p99 0.80 ms; Cassandra write 58,616 ops/s, p99 1.50 ms; Cassandra read 50,068 ops/s, p99 1.60 ms](benchmark.svg)

`cassandra-stress` against PlexDB `f8c7e79` and `cassandra:5.0`, 2026-12-25. 100,000 operations, 16 client threads, median of 4 runs. AMD Ryzen 5 9600X 6-Core Processor, CT1000P3PSSD8 (btrfs), server and client sharing CPUs 0-3. PlexDB syncs every write to disk before answering; Cassandra's default syncs every 10 seconds. [Method](https://github.com/patricklbell/plexdb/blob/master/tools/bench/README.md).
