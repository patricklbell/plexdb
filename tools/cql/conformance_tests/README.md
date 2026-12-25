# CQL Conformance Tests

Runs Apache Cassandra CQL tests (ported to Python by ScyllaDB) against `cql`.

## Quick start

```bash
# Build the server
cmake -B build -G Ninja -DPLEXDB_ENABLE_TESTS=ON -DPLEXDB_ENABLE_PLUGINS=ON -DPLEXDB_DEBUG=ON
ninja -C build plexdb_cql_server

# Run all tests
bash tools/cql/conformance_tests/run.sh

# Run a single test (pytest -k expression)
bash tools/cql/conformance_tests/run.sh -t "testInsert"

# Stop on first failure
bash tools/cql/conformance_tests/run.sh -x -t "testInsert"

# List available tests
bash tools/cql/conformance_tests/run.sh -l

# Write server log to a directory
bash tools/cql/conformance_tests/run.sh -L /tmp/cql_logs -t "testInsert"
cat /tmp/cql_logs/server.log
```

## Options

| Flag | Description | Default |
|------|-------------|---------|
| `-b <path>` | plexdb_cql_server binary | `./build/cql/plexdb_cql_server` |
| `-P <port>` | Native protocol port | `9042` |
| `-r <ref>` | ScyllaDB git ref for test source | `master` |
| `-t <expr>` | pytest `-k` filter expression | run all |
| `-x` | Stop on first failure | off |
| `-l` | List tests only | off |
| `-L <dir>` | Write server stdout/stderr to `<dir>/server.log` | off |

## Skips and expected failures

`skiplist.txt` gives the reason for every skipped test. Tests upstream marks `xfail` fail on ScyllaDB;
run them with `PYTEST_ADDOPTS=--runxfail` to see what plexdb does.

## Status badge

Each push to master runs `status_matrix.py` on the pytest JUnit report and publishes the feature
table and badge to the `cql-status` branch, with the benchmark graph from `tools/bench/report.py`.
Tests are grouped by module and skip reason (`FEATURES` in the script).
An `xfail` is listed separately and left out of the score; an `xpass` counts as a pass.

## Architecture

```
tools/cql/conformance_tests/
  run.sh          ← Fetches upstream tests, sets up venv, runs pytest
  conftest.py     ← Pytest fixtures: server lifecycle, CQL session, keyspace
  util.py         ← Helper functions expected by upstream test porting layer
  nodetool.py     ← No-op shims for nodetool operations
  test_materialized_view.py ← The one helper upstream porting.py imports from it
  status_matrix.py ← Turns the JUnit report into the feature table and badge
  pytest.ini      ← Minimal pytest config
  .gitignore      ← Ignores fetched tests, venv, pycache
```

Tests are fetched from `scylladb/scylladb` and placed in `scylla_cql_tests/`.
The `conftest.py`, `util.py`, `nodetool.py` and `test_materialized_view.py` shims are copied
into the test directory to provide the fixtures and helpers the upstream tests expect.
