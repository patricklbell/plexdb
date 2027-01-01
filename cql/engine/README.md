# cql engine

`execute(database, bound statement, keyspace, sink)` runs one statement, with the values bound to it, in the transaction its kind
needs:

| Statement                   | Transaction                                          |
|-----------------------------|------------------------------------------------------|
| USE                         | none                                                 |
| SELECT                      | read, at the durable snapshot; rows go to the sink   |
| INSERT, UPDATE, DELETE      | write                                                |
| DDL                         | write; publishes the next schema version             |
| roles and permissions       | write; publishes the next principals. LIST reads     |

Statements and value types come from `cql.language`, shared with the parser and the protocol.
A request reaches the engine through `cql.prepared` (parses and prepares statements, numbers and types their
markers) and is answered by `cql.native` (decodes requests, encodes results and maps failures to protocol
error codes).

A column that a SELECT only outputs is not decoded. Its stored bytes are its native protocol body, so
the sink gets a view of them (`ResultValue`). Filters and expressions read decoded values.

| Folder      | Contents                                                                        |
|-------------|---------------------------------------------------------------------------------|
| `.`         | `execute`, `Database`, statement plans, results, the row sink, tracing          |
| `auth/`     | roles, permissions on resources, authorization, the statements that manage them |
| `plan/`     | what a WHERE clause may say, the keys and indexes that find its rows, the plans of SELECT, INSERT, UPDATE and DELETE |
| `mutation/` | writes: INSERT, UPDATE, DELETE, conditional statements and batches              |
| `execute/`  | SELECT and DDL, name resolution, expression evaluation and generated tables     |
| `schema/`   | the in-memory schema, its store in the system_schema tables, the built-in tables |
| `storage/`  | key encoding, row records, B-tree iteration, indexes, whole-row access          |
| `tests/`    | statements run against a whole engine; a unit's own tests are beside it         |

## Planning and binding

```
plan(schema, statement) -> plan      once for a prepared statement, else once per request
bind(plan, values)      -> keys, key ranges and typed values, once per request
execute                              reads or writes rows
```

A plan holds everything that does not depend on a request's values: resolved columns, which
relations of WHERE find rows and which filter them, constants converted to their column's type. It
fails on whatever is wrong for any values, so PREPARE reports it. Binding evaluates the remaining
terms, those with a marker or a function call, and never changes the plan. Neither step reads rows.
A batch binds all of its statements before it applies the first, and a conditional statement reads
the rows it checks between binding and writing.

A plan points into its statement and into the schema version it was made for. `cql.prepared` keeps
the statement and plan together, and a request holds both until it has been answered. A transaction
uses a plan only when it was made for the schema version the transaction sees, and otherwise plans
the statement again.

## Published versions

The schema and the principals (each role with everything it may do) are kept in memory as
`Versions`. A published version is never changed. A transaction that writes the rows behind one
builds the next inside the transaction and publishes it before committing, tagged with the seq its
commit takes. A read uses the newest version at or before its snapshot, a write uses the newest,
and PREPARE uses the durable one. So a statement is authorized by the roles of the snapshot it
runs in, and there is no cache to expire.

## Where the schema lives

The schema is rows in the `system_schema` tables (`keyspaces`, `tables`, `columns`, `indexes`,
`types`, `dropped_columns`, ...), which are ordinary B-tree tables read and written through
`storage/row_store`. `system_schema.plexdb_storage` holds what Cassandra's tables do not: the root
page of each table and index, and the record slot of each column. Its key is
`((keyspace_name), table_name, kind, name)`, so it can hold more per-object storage facts later.

The built-in keyspaces and tables are generated from `cql/codegen/builtin.json`, with
Cassandra's table ids. Their roots are found through the directory entries `cql.storage`, `cql.format`
(the stored layout, `schema::SCHEMA_FORMAT_VERSION`) and `cql.builtin` (a hash of the built-in
spec; when it changes the built-in rows are rewritten on open).

A built-in table is either *stored* (a B-tree, like any user table) or *generated*
(`system.local`, `system_views.*`, `system_virtual_schema.*`): its rows are computed from the
schema and node on each read by `execute/generated_tables`, then sorted and filtered by key like a
stored table's. No built-in keyspace accepts DDL or DML.

## Where rows live

A table is a tree of partitions, and each of its indexes is a tree. All map a typed key to a
*record* (`storage/records`):

| Tree                     | Key                                      | Record                                        |
|--------------------------|------------------------------------------|-----------------------------------------------|
| partitions               | token, partition key                     | the row, or for a table with clustering keys the page of the partition's clustering tree, then its static cells |
| clustering, per partition | clustering key                          | the row                                       |
| index                    | value, token, partition key, clustering key | empty: a hit looks the row up by its key   |
| deletions                | token, partition key                     | the partition's deletions, which reads never see |

A record lies in its leaf beside its key, so reading a small row reads no further page. One too
long for a leaf, about a quarter of a page in the partitions tree and an eighth in a clustering
tree, goes to a blob instead, and the leaf holds the blob's page. Key columns are stored only in the
keys. Partitions are keyed by token; `storage/partition_tree` keeps those that share one apart.

## Reloading what a DDL changed

A DDL writes its rows and marks what it changed in `store::Changes`; `store::refresh` reloads only
the marked tables, or the whole keyspace when a user type changed. A schema holds its keyspaces,
and a keyspace its tables, in a `SharedList`: a persistent list whose nodes are reference-counted
allocations, so the next version shares the nodes after the one that changed and rebuilds those
before it. A changed table or keyspace goes to the front, so the nodes rebuilt are those changed
since. Versions are pinned and released in any order, so the nodes are reference counted; the
engine runs on one thread, so the count is not atomic.
