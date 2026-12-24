---
applyTo: "**/*.test.cpp"
---

# Test File Guidelines

When writing or modifying test files, follow these guidelines:

## Framework
- Tests use the Catch2 testing framework
- Reference: https://github.com/catchorg/Catch2/blob/devel/docs/

## Conventions
- Test files are named `*.test.cpp` and placed alongside the code they test. Tests that run CQL statements against a whole engine are in `cql/engine/tests/` and use `cql/test/engine_helpers.test.cppm`
- Tests may use STL but should prefer the `plexdb` library where possible
- Before writing a helper, look for one in core (`join`, `contains`, `sort`, ...) or in the `test/` folders; add a generally useful one there rather than in the test file
- A feature that is missing gets a test of how it should behave, tagged `[!shouldfail]`, rather than a test that it is rejected
- Use descriptive test case and section names

## Test Structure
```cpp
#include <catch2/catch_test_macros.hpp>

TEST_CASE("descriptive name", "[tag]") {
    SECTION("specific scenario") {
        // Arrange
        // Act
        // Assert with REQUIRE, CHECK, etc.
    }
}
```

## Running Tests
- Build: `cmake -B build -G Ninja -DPLEXDB_ENABLE_TESTS=ON -DPLEXDB_ENABLE_PLUGINS=ON -DPLEXDB_DEBUG=ON && ninja -C build`
- If `ninja` completes successfully, ignore if it says there is "no work to do" or has incomplete output. It likely succeeded.
- Run all: `./build/core/core_tests --skip-benchmarks` or `./build/cql/cql_tests --skip-benchmarks`
- Run specific tags: `./build/cql/cql_tests --skip-benchmarks "[tagname]"`

## Debugging Test Failures
- Build with `-DPLEXDB_ENABLE_PLUGINS=ON` so log messages appear in failing tests.
- All `plexdb::plugin` messages are routed to Catch2 `UNSCOPED_INFO` by the test log consumer (`test/plugin_consumer_helper.test.cpp`). When a test fails, all log messages emitted during that test case are printed alongside the failure.
- To add diagnostic logging in production code, create a `plexdb::plugin::Producer` and use `plexdb::plugin::message(producer, Level::Debug, str8)` where `str8` is a `String8`. This is zero-overhead when logging is disabled at build time. Registration is lazy — the producer registers itself on first use.
- For numeric metrics without string formatting overhead, create a `plexdb::plugin::Stat` with a `StatType` (`Counter` or `Gauge`) and use `plexdb::plugin::stat(s, value)`. The stat's name and type are registered automatically on first fire. Default type is `Gauge`.
- When a consumer registers, all known producers and stat metadata are replayed (catch-up).
- Custom log consumers can be registered via the plugin ABI (`plexdb_plugin_register_consumer` in `core/plugin_abi/plugin_abi.h`). Write a consumer to filter by producer ID, log level, or stat ID.
- The OTLP plugin (`plugins/otel/otel_plugin.cpp`) exports metrics via OpenTelemetry (OTLP/gRPC).
- Parse errors are reported via `UNSCOPED_INFO` through `cql/test/parsers_error_reporter.helper.cppm` and also through the log system (`cql::log::cql_parse_error` at `Level::Error`).

## Benchmarks
- Catch2 supports benchmarks but use them sparingly
- Always use `--skip-benchmarks` for normal test runs
- Carefully consider before adding new benchmarks

## Code Style in Tests
- Follow the same minimal commenting style as production code
- Do not explain obvious test setup or assertions
- Do not add tests which will obviously pass. Do not check static constants or configuration value. Focus on testing behavior and edge cases.
- Decouple tests from implementation details where possible to allow for refactoring without breaking tests.
