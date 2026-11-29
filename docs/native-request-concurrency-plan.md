# Concurrent requests per CQL connection

Today `connection_loop` (`cql/native/native.cpp`) reads one envelope, awaits its handler, then
reads the next. A connection therefore has at most one request in flight. Drivers multiplex
many client threads over a few connections, so group commit only sees as many concurrent
writers as there are connections:

| Durable writes, 16 client threads | Server batch size | Throughput |
|---|---|---|
| driver default connections | 4.0 tx | 2.1k op/s, p50 7.5 ms |
| 16 connections | 12 tx averaged over this run and the next | 3.9k op/s, p50 3.9 ms |
| 64 threads, 64 connections | (see above) | 10.7k op/s, p50 5.3 ms |

This plan makes a connection process its requests concurrently, so throughput depends on the
number of client threads, not connections.

---

## 1. What the protocol allows

- Every request carries a **stream id**. Responses carry the request's stream id and may be sent
  **in any order** (v3+ allows 32768 streams per connection). A client may not reuse a stream id
  until it has received that stream's response.
- The protocol gives **no ordering between requests that are in flight at the same time**. A
  client that needs B to observe A waits for A's response before sending B, and drivers do this.
  Cassandra itself runs a connection's requests concurrently on its request executor.
- So, apart from connection-state changes (§2), requests in flight on one connection are
  independent, and running them concurrently is exactly what clients expect.

What "concurrent" means for the data: each request is its own pager transaction. Two in-flight
writes to the same key are ordered by commit sequence, which is allowed because the client did
not wait for either. A read in flight alongside a write may or may not see it. This is the same
rule as across connections today.

## 2. Dependencies: what must not run concurrently

| Request | Touches | Rule |
|---|---|---|
| `STARTUP` | `version`, `compressed`, `framed` (v5 outer framing starts *after* READY) | **barrier**: drain in-flight, handle inline; nothing is dispatched until READY is sent |
| `AUTH_RESPONSE` | `authenticated` (multi-step SASL) | **barrier** |
| any request before the connection is ready (`started && authenticated`) | handshake state | handled inline, as today |
| `REGISTER` | `events` mask | inline: cheap, and event delivery should start in request order |
| `OPTIONS` | nothing | concurrent once ready (inline before) |
| `QUERY` / `EXECUTE` / `BATCH` | engine, pager; reads `keyspace` | **concurrent**; each request snapshots `keyspace` at dispatch |
| `USE ks` (QUERY or prepared) | writes `keyspace` | concurrent; its result updates `c.keyspace` when it completes |
| `PREPARE` | engine prepared cache | concurrent; the PREPARE → EXECUTE dependency is enforced by the client (it needs the id) |

**`USE` without a barrier.** A request dispatched before a USE completes uses the old keyspace, and
one dispatched after uses the new one. That is the semantics Cassandra gives, because its client
state is updated when the USE executes, and it is safe once every request copies the keyspace at
dispatch.

Three handlers currently keep a `String8` *view* of `c.keyspace` across suspensions
(`native.cpp:1670`, `:1682`, `:1789`); a concurrent USE would free it under them. Each request
gets an owned `AutoString8` copy instead. If a deterministic order is ever wanted, making USE a
barrier is a one-line change to the dispatch table.

**Already safe:**
- Response writes are serialized per connection by `c.write_lock`, including v5 outer
  framing and event pushes.
- EXECUTE copies what it needs from the prepared-cache entry before its first suspension.
- The engine and native layers never hold the scratch arena across a suspension.
- The pager already runs transactions from different connections concurrently.

## 3. Mechanics

**Request ownership.** Each dispatched request becomes a root `coroutine::Task<>` owned by the
connection, resumed manually like the pager's flush task:

```cpp
struct InFlightRequest {
    DynamicArray<U8>  envelope; // owned copy: v5 frames reuse `payload`, large envelopes reuse `large`
    coroutine::Task<> task;
};

struct ConnectionState {
    ...
    DynamicArray<InFlightRequest*>  in_flight;
    Deque<std::coroutine_handle<>>  slot_waiters;  // loop waits here when the bound is reached
    Deque<std::coroutine_handle<>>  drain_waiters; // barriers and close wait for in_flight == 0
    bool                            closing = false;
};
```

**Dispatch loop:**

```
read envelope (v4) or envelopes from a v5 frame
if !ready or op is a barrier:
    wait until in_flight == 0          # drain
    handle inline
else:
    while in_flight.length >= max_in_flight_per_connection: wait on slot_waiters
    copy envelope bytes, spawn request task, resume it (runs until its first suspension)
```

- **Completion:** the request's last step removes it from `in_flight`, wakes one slot waiter,
  and wakes the drain waiters once `in_flight` is empty. A finished task is destroyed from the
  loop, never from inside its own frame.
- **Bound:** `--max-in-flight-per-connection` (default 128). When it is reached the loop stops
  reading, so TCP pushes back on the client. Memory is bounded by bound × envelope size.
- **Errors and close:** a request that needs the connection closed (`write_failed`, a protocol
  error) sets `closing`. The loop stops reading, drains in-flight, then returns.
  `handle_connection` already waits on `write_lock` before freeing the connection.
- **v5:** the envelopes of a self-contained frame are dispatched one by one, each with its own copy.
  A large envelope is dispatched once complete, as today.

**Per-request state audit** (done once, before enabling):
- `keyspace` views → owned copies.
- `c.version` / `compressed` / `framed` are only written during the handshake barrier.
- Engine-wide mutable state touched outside a pager transaction: prepared cache insert,
  `cached_virtual_rows`, `broadcast_schema_change`. Each must not suspend between its read and
  its write, or must be guarded.

## 4. Expected effect

The measured "16 connections" row stands in for "16 in-flight requests on any number of
connections". With driver defaults that gives:
- 16 threads: **~2.1k → ~3.9k op/s**, p50 7.5 → ~3.9 ms;
- 64 threads: **~10.7k op/s**.

Throughput is about N / (2 × flush), because a request usually waits for the in-flight fsync
and then its own.

The next lever after this is overlapping flushes: write batch k+1 while batch k's fsync is in
flight, then a single fsync covers both. That would move latency toward one flush cycle
(≈1.9 ms) and roughly double throughput at a fixed client count.

Reads do not speed up from this alone, because readers still take the pager's exclusive lock.
That is `concurrent-readers-plan.md`.

## 5. Phases and tests

1. **Audit fixes:** keyspace copies and a dispatch classification table. No behaviour change.
2. **In-flight table, dispatch loop, bound, drain, close.**
   - Tests:
     - N pipelined INSERTs on one connection without waiting all get responses (any
       order, correct stream ids), with one fsync per batch (pager stat).
     - A query pipelined behind STARTUP waits for READY.
     - USE then a pipelined query: a query sent after the USE's response sees the new keyspace.
     - The in-flight bound stops reads.
     - Client disconnect with requests in flight drains without use-after-free.
     - A v5 frame carrying several envelopes dispatches each with intact bytes.
3. **Benchmark:** the cassandra-stress durable profile at driver-default connections, 16 and 64
   threads.
