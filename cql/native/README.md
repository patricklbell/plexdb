# cql native protocol

The CQL native protocol (v3–v5) server, in four layers:

| Layer     | Modules                                     | Holds                                                    |
|-----------|---------------------------------------------|----------------------------------------------------------|
| protocol  | `protocol`, `decode`, `encode`, `framing`, `connection`, `auth` | wire constants, message codecs, the socket and its negotiated format (`Connection`) |
| transport | `secure_transport`                          | TLS around the socket's send and receive, unseen by the other layers |
| session   | `session`                                   | STARTUP, authentication, REGISTER and the keyspace (`Session`) |
| request   | `request`                                   | QUERY, PREPARE, EXECUTE, BATCH: decode → `cql.prepared` → `engine::execute` → respond |

`native` is the server: it reads envelopes, runs session messages on the connection's own loop
and statements as concurrent tasks, applies what a request returns (a new keyspace, a schema
change to send to subscribers) and owns each connection's state.

A request copies its envelope and the session keyspace when it is dispatched, so it never reads
the connection's buffers or session. Requests and event sends may outlive the connection's
coroutine; the connection's state is freed once the coroutine has ended and none of them is
running.
