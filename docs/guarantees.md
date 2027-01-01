# Guarantees

What you can rely on when you use plexdb. This describes the current version; later versions may
differ.

`CQL` is `plexdb_cql_server`. `KV` is the RESP server, which keeps its data in memory only.

| Guarantee | Holds in |
|-----------|----------|
| **Saved once answered.** A write that was answered without an error survives a crash or power loss. | `CQL` |
| **All or nothing.** A statement, batch or command takes effect as a whole or not at all, even if the server crashes. If it returns an error, it had no effect. If you get no answer, it may or may not have taken effect. | all |
| **One at a time.** Statements, batches and commands behave as if they ran one after another, and each sees every one that was answered before it was sent. | all |
| **Latest timestamp wins.** When two writes set or delete the same value, the one with the higher timestamp is kept. Timestamps set by the server always increase, even if the system clock is set back. | `CQL` |
| **Safe conditions.** With `IF`, no other write can come between checking the condition and writing. | `CQL` |
| **In order.** Commands on one connection run, and are answered, in the order you sent them. | `KV` |
| **Stops on disk errors.** If reading or writing a file fails, or the write-ahead log is damaged, the server stops or refuses to start rather than lose saved writes silently. | `CQL` |

These depend on a disk that keeps what it reports as synced and returns it undamaged, and on no other
program changing the database's files.

## Not guaranteed

| Not guaranteed | Applies to | In Cassandra |
|----------------|------------|--------------|
| An answer within a certain time. | all | not guaranteed either |
| That data is kept once the server stops. | `KV` | |
| That the last write wins when the client sets timestamps, as many drivers do by default. The higher timestamp wins, even if that write came first. | `CQL` | not guaranteed either |
| The order of requests sent without waiting for the answer to the one before, even on one connection. | `CQL` | not guaranteed either |
| That all pages of a query show the same moment. Rows can change between pages. | `CQL` | not guaranteed either |
| That data with a TTL expires on time if the system clock is wrong. | `CQL` | not guaranteed either |
| That a list keeps the order you added elements in, if the system clock was set back before a restart. | `CQL` | not guaranteed either |
| That deleted data stays deleted when a write with an older timestamp arrives later than `gc_grace_seconds`. | `CQL` | not guaranteed either |
| That a counter can be used again after you delete it. | `CQL` | not guaranteed either |
