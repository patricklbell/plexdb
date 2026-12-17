## User-defined functions and aggregates

Plan for `CREATE/DROP FUNCTION`, `CREATE/DROP AGGREGATE`, their `system_schema` tables, and the
runtime that executes their bodies. The gap and its test counts are listed in
[`cql-conformance-status.md`](cql-conformance-status.md#user-defined-functions-and-aggregates)
(62 conformance tests, ~15 driver metadata tests).

---

### Background: what CQL defines, and why

**A function is a schema object, identified by its signature.** Cassandra keys a function by
`(keyspace, name, argument types)`, not by name, so `f(int)` and `f(text)` are two functions.
Overloading exists because CQL has no implicit conversion between most types: one name per
argument type would be unusable. This shapes everything downstream:

- `system_schema.functions` is partitioned by keyspace and clustered by
  `(function_name, argument_types)` (already declared in `cql/codegen/builtin.json`).
- `DROP FUNCTION ks.f` without a signature is only valid when exactly one overload exists;
  otherwise the client must write `DROP FUNCTION ks.f(int)`.
- A call site must pick one overload from the argument types (see *resolution* below).
- Native functions (`now`, `token`, `blobAsText`, …) are the same kind of object, living in the
  `system` keyspace. User functions cannot be created in `system` or other system keyspaces.

**Statement shapes.**

```
CREATE [OR REPLACE] FUNCTION [IF NOT EXISTS] [ks.]name ( [arg_name type, ...] )
    (CALLED | RETURNS NULL) ON NULL INPUT
    RETURNS type
    LANGUAGE lang
    AS 'body' | $$body$$
DROP FUNCTION [IF EXISTS] [ks.]name [ ( type, ... ) ]

CREATE [OR REPLACE] AGGREGATE [IF NOT EXISTS] [ks.]name ( type, ... )
    SFUNC state_fn STYPE state_type [FINALFUNC final_fn] [INITCOND term]
DROP AGGREGATE [IF EXISTS] [ks.]name [ ( type, ... ) ]
```

- `OR REPLACE` and `IF NOT EXISTS` are mutually exclusive. Replacing keeps the signature, and the
  new return type must match the old one: callers (prepared statements, aggregates using it as
  `SFUNC`/`FINALFUNC`) were typed against it.
- The null-input clause is mandatory, and it is a semantic switch, not a hint.
  `RETURNS NULL ON NULL INPUT` means the body is never called if any argument is null; the result
  is null. `CALLED ON NULL INPUT` hands nulls to the body. Making the author choose avoids a
  silent default: a body written for non-null input would otherwise crash or return garbage on
  a sparse column.
- Argument names are only for the body; they don't affect identity. Duplicate names are
  rejected.

**Aggregates are a fold over user functions.** A UDA is
`final(fold(sfunc, initcond, rows))`: `SFUNC(state, args...) → state` per row, then optional
`FINALFUNC(state) → result`. Defining aggregates in terms of scalar UDFs means only one thing
runs user code (the function runtime). Consequences:

- `SFUNC` must exist in the aggregate's keyspace with signature `(STYPE, args...)` and return
  `STYPE`. `FINALFUNC` takes `(STYPE)`. Without one, the result type is `STYPE`.
- `INITCOND` is a CQL literal of `STYPE`, stored as canonical CQL literal text in
  `system_schema.aggregates.initcond`, because drivers read it back for `DESCRIBE`. Absent means
  the initial state is null.
- The null-input rule applies to `SFUNC` too: a `RETURNS NULL ON NULL INPUT` state function
  skips rows (and stays null while the state is null), which is how `count`-like aggregates
  ignore nulls without special casing.
- An aggregate is evaluated per group (`GROUP BY`), or once over the whole result.

**Name resolution.** An unqualified name resolves against both `system` (native functions) and
the statement's keyspace; a qualified name only against its keyspace. A function can only use
user types of its own keyspace, so a schema snapshot of one keyspace is self-contained.

**Overload resolution.** Each candidate with the right arity is scored per argument as exact
match, weakly assignable (a literal or bind marker that fits, e.g. `1` to `bigint`), or not
assignable. One exact match wins. Otherwise exactly one assignable candidate must remain; two or
more is an "Ambiguous call … use type casts to disambiguate" error, none is "none of its type
signatures match". A bind marker in an argument takes its type from the chosen overload (the
prepared metadata names it `argN(ks.fname)`), so a marker that leaves the call ambiguous needs
a cast. This is why the resolver must see argument *types*, not values: it runs at prepare time.

**Dependencies are enforced on drop.** Schema objects reference each other, and Cassandra
rejects a drop that would leave a dangling reference rather than cascading:

- `DROP TYPE` fails while a function or aggregate signature, return type or `STYPE` uses it.
- `DROP FUNCTION` fails while an aggregate uses it as `SFUNC` or `FINALFUNC`.
- `DROP KEYSPACE` drops all of its functions and aggregates.

**Clients see functions through metadata and events.** Drivers build their schema model from
`system_schema.functions` and `aggregates` (type columns are CQL type strings such as
`frozen<list<int>>`, `language` is lower-case), and listen for `SCHEMA_CHANGE` events whose
target is `FUNCTION` or `AGGREGATE`. Those events carry the argument type list in addition to
keyspace and name, because the name alone doesn't identify an overload. A function that throws
returns the protocol's `FUNCTION_FAILURE` error (0x1400, with keyspace, name and argument
types), distinct from `INVALID`, so clients can tell a bad query from a failing body.

**Where calls may appear.** Selectors (`SELECT f(c) …`, nested calls, aggregates), and terms in
`WHERE`, `INSERT … VALUES` and `UPDATE … SET`. In a term, all arguments are constants or bind
markers, so the call is evaluated once per execution, not per row. The result column of a
selector call is named after the call, e.g. `ks.f(c)`.

**Why UDFs are off by default.** A UDF runs arbitrary code inside the server. Cassandra gates it
behind `user_defined_functions_enabled` and runs Java bodies under a security manager with warn
and fail timeouts. ScyllaDB has no JVM and uses Lua (and WASM) with instruction and memory
limits, because a body that loops forever must not stall the shard's reactor. Ours is the same
situation as ScyllaDB's: one coroutine scheduler per thread, so a runaway body blocks every
request on it.

---

### Language: Lua first

The upstream bodies are `LANGUAGE java` (30) with Lua equivalents written for ScyllaDB through
`java_or_lua()` in `porting.py` and `uf_java_test.py`, plus a handful of WASM tests that read
`.wat` files from a ScyllaDB build. Our shim's `is_scylla()` returns `False`, so the suite sends
Java today.

| Option | Verdict |
|--------|---------|
| Java | No. Needs a JVM or a Java-subset interpreter whose semantics (boxing, `String` and collection APIs) diverge on every non-trivial body. |
| **Lua 5.4** | **Yes.** ~30 kLOC of C (MIT), vendored like `lz4`/`murmur3`. Custom allocator gives a hard memory cap; a count hook gives an instruction budget and can `lua_yield` (5.4 allows yielding from count hooks), so a body runs in slices between scheduler yields. ScyllaDB's Lua type mapping and the Lua bodies already in the suite give us a spec and tests. |
| WASM | Later, if at all. A runtime (wasmtime, WAMR) is a much larger dependency, and only a few tests use it. |

The shim change is one predicate: make `java_or_lua()`, `java_or_lua_dollar()` and `language()`
consult a new `udf_language(cql)` that returns `lua`, leaving `is_scylla()` false for everything
else. `uf_types_test.py` probes Lua itself and then needs WASM files; it stays skipped.

`LANGUAGE java` (and anything other than `lua`) is rejected at `CREATE` with Cassandra's
wording for an unsupported language.

---

### Design

#### One function model for native and user functions

Today native functions are a name-keyed registry (`build_function_registry` in
`evaluator.cpp`), and the planner special-cases `ttl`, `writetime`, `token` and `<T>As<U>` by
name; `SelectOp::FuncCall` returns only a `type::Basic` and takes only columns or literals as
arguments. UDFs need typed signatures and overloads, so native functions move to the same
model rather than UDFs getting a second lookup path:

```
Function:
    keyspace, name
    arg_types        : list of type::Type
    arg_names        : list of name               (UDF only)
    return_type      : type::Type
    called_on_null   : bool
    impl             = Native(fn pointer) | Lua(source, bytecode)

Aggregate:
    keyspace, name, arg_types
    state_fn, final_fn : Function*                 (resolved at load)
    state_type         : type::Type
    initcond           : Optional<value of state_type>
    impl               = Native(init, step, finish) | User
```

Native signatures go in `cql/codegen/builtin.json` beside the built-in tables, generated into
the `system` keyspace. That also produces every `typeAsBlob`/`blobAsType` pair and the
snake_case aliases from one table instead of hand-written lambdas. `ttl`, `writetime` and
`token` stay special (they read cell metadata or key columns, not values), but are resolved
through the same lookup so errors and column naming match.

#### Schema

- A keyspace gets `Shared<UserFunctions>` beside `Shared<UserTypes>`: functions and aggregates
  by name, each name a list of overloads. Snapshots stay immutable; a change reloads the
  keyspace (`store::mark_keyspace`).
- `store::put_function`, `drop_function`, `put_aggregate`, `drop_aggregate` write rows of the
  existing `system_schema.functions` and `aggregates` tables; `store::load`/`refresh` read them
  back, parsing type strings with the same parser as `system_schema.columns`. The tables already
  exist, so no `SCHEMA_FORMAT_VERSION` bump.
- Load order within a keyspace: types, then functions, then aggregates (which resolve
  `SFUNC`/`FINALFUNC` to `Function*` in the same snapshot).
- Prepared statements already re-prepare on a schema version change, so `CREATE OR REPLACE`
  and `DROP` invalidate them without extra work.

#### Lua runtime (`cql.engine.udf`)

- **Compile at `CREATE`.** `luaL_loadbuffer` rejects syntax errors as `InvalidRequest` before
  anything is stored. The bytecode (`lua_dump`) is kept in the schema snapshot: immutable bytes,
  safe to share between threads.
- **One `lua_State` per scheduler thread**, never shared: a Lua state is single-threaded. It
  caches loaded functions keyed by (keyspace, name, signature, schema version).
- **Sandbox.** Open only `base` (without `load`, `loadfile`, `dofile`, `require`,
  `collectgarbage`), `string`, `table`, `math`, `utf8`. No `io`, `os`, `package`, `debug`.
- **Limits.** Allocator capped per call; instruction budget via a count hook. The hook yields
  every N instructions so the calling coroutine can `co_await coroutine::yield()` and let other
  requests run; past the total budget the call fails with `FUNCTION_FAILURE`. Limits are server
  config, with the enable flag (default off; the test runners turn it on).
- **Calls are coroutines.** `call(fn, args) → Task<Result<value>>`, because a slice boundary is
  a suspension point. Arguments are passed by value into the frame (see the coroutine rules in
  `AGENTS.md`).
- **Value mapping**, following ScyllaDB's documented mapping: integer types → Lua integer,
  `float`/`double` → number, `text`/`ascii`/`blob` → string, `boolean` → boolean, list/set →
  sequence table, map/UDT → keyed table, tuple → sequence table, `varint`/`decimal` →
  userdata with arithmetic metamethods. Return values convert back to the declared type and
  fail the call if out of range or the wrong shape. The mapping is a walk over `type::Type`,
  next to the value codec.

#### Planning and execution

- **Resolution** lives in the planner and runs at prepare time: collect candidates (`system` +
  statement keyspace, or the qualified keyspace), score, pick or fail with Cassandra's wording.
  The chosen `Function*` and its return type become part of the plan.
- **Selector expressions.** Replace the flat `SelectOp` list (with its `conversions` stack) by a
  small expression tree: `Column | Literal | BindMarker | Call{fn, args} | Cast | Aggregate`.
  Nesting (`f(g(c))`, `f(c) AS x`, `CAST(f(c) AS text)`) then needs no special cases.
- **Terms.** `FunctionCall` terms in `WHERE`, `VALUES` and `SET` resolve against the receiver
  column type and evaluate once per execution, before the row loop.
- **Aggregation stage.** `SelectOutput::Count` becomes a general stage holding one state per
  aggregate selector (per group under `GROUP BY`): `init`, `step(row)`, `finish`. Native
  `count`, `min`, `max`, `sum`, `avg` and UDAs are all instances. Native aggregates come first:
  they are a "fix now" item in the status doc and exercise the stage without Lua.

#### Protocol and errors

- `SchemaChangeTarget::Function` and `::Aggregate`; `SchemaChanged` gains an argument type list,
  encoded as the `[string list]` the v4+ event body requires.
- `FailureKind::FunctionFailure`, encoded as error 0x1400 with keyspace, function name and
  argument types.

#### Dependency checks

`DROP TYPE` scans the keyspace's functions and aggregates; `DROP FUNCTION` scans its aggregates;
both fail with Cassandra's wording. `DROP KEYSPACE` already removes every row of the keyspace
from each schema table (`store::drop_keyspace`), which covers the two new tables.

---

### Phases

Each phase lands with tests and leaves the suite no worse. Counts in brackets are what the phase
should move from fail to pass; confirm against the run before updating `mustpass.txt`.

1. **Typed native functions.** Signatures in `builtin.json`, the resolver, the selector
   expression tree, function calls in terms. No user-visible new statements. Closes most of the
   native-function and `CAST` items under *Functions and aggregates* in the status doc.
2. **Aggregation stage** with native `count(col)`, `min`, `max`, `sum`, `avg` (Cassandra's
   overflow and precision rules). Closes most of `aggregation_test` that doesn't create a UDA.
3. **UDF DDL without a runtime.** Grammar, `system_schema.functions` rows, load/refresh,
   `SCHEMA_CHANGE` events, `DROP` rules, overloads, `CREATE OR REPLACE`, resolution of user
   functions at call sites (execution returns `FUNCTION_FAILURE` until phase 4). Closes the
   creation/drop/error tests in `uf_test.py` and driver metadata tests that only need the rows.
4. **Lua runtime.** Vendor Lua, sandbox, limits, value mapping, the enable flag, the shim's
   `udf_language()`. Closes the execution tests in `uf_test.py` and `uf_java_test.py`.
5. **UDAs.** Aggregate DDL, `system_schema.aggregates`, `INITCOND` canonicalisation, user
   aggregates in the aggregation stage. Closes the UDA half of `aggregation_test`.
6. **Permissions** (`EXECUTE`, `uf_auth_test.py`) wait for
   [roles and permissions](cql-conformance-status.md#roles-and-permissions).

`docs/guarantees.md` gets an entry when phase 4 lands (UDFs are off by default; a body is
bounded in time and memory and cannot reach the filesystem or network).

### Open questions

- Budget defaults. ScyllaDB's are a time limit and an allocation limit per call; an instruction
  budget is deterministic and easier to test, but needs a sensible default per call and per
  aggregate.
- Whether a UDF failure inside an aggregate aborts the whole `SELECT` (Cassandra: yes) once
  results are streamed in pages.
- Multiple shards: function calls are shard-local, but a UDA over a scatter-gather scan needs a
  merge step Cassandra doesn't define (it has no partial aggregation). Gathering rows to one
  shard and folding there is correct; anything faster is out of scope.
