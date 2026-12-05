# cql engine

`execute(database, statement, keyspace, sink)` runs one statement in the transaction its kind
needs:

| Statement                   | Transaction                                          |
|-----------------------------|------------------------------------------------------|
| USE                         | none                                                 |
| SELECT                      | read, at the durable snapshot; rows go to the sink   |
| INSERT, UPDATE, DELETE      | write                                                |
| DDL                         | write; publishes the next schema version             |

A request reaches it through `cql.prepared` (parse, type and bind the values) and is answered by
`cql.native` (decodes requests, encodes results and maps failures to protocol error codes).

| Folder      | Contents                                                                   |
|-------------|----------------------------------------------------------------------------|
| `.`         | `execute`, `Database`, results, the row sink                               |
| `execute/`  | one executor per statement kind, and the planner they share                |
| `schema/`   | the schema, name resolution, and the system tables built from it           |
| `storage/`  | key encoding, row records, B-tree iteration, indexes                       |
| `language/` | statements, value types and expression evaluation (shared with the parser and protocol) |

## Schema versions

A published schema version is never changed. A DDL loads the next version inside its write
transaction and publishes it before committing, tagged with the seq its commit takes. A read
uses the newest version at or before its snapshot, a write uses the newest, and PREPARE uses
the durable one.
