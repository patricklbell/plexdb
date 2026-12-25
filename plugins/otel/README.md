Exports plexdb metrics and log events via OpenTelemetry (OTLP/gRPC).

- `Counter` stats → OTLP Counter instruments (cumulative deltas)
- `Gauge` stats → OTLP Gauge instruments (point-in-time)
- Log messages with a `message_id` → OTLP log records; the attribute name is formed as `<producer>.<message_id>` with the `otlp.` producer prefix stripped

## Usage

```sh
LD_PRELOAD=/path/to/libplexdb_otel_plugin.so plexdb_cql_server /path/to/db
```

The server must be built with `-DPLEXDB_ENABLE_PLUGINS=ON`, as release builds are. The RPM installs the
plugin in `/usr/lib64/plexdb/plugins` and the DEB in `/usr/lib/plexdb/plugins`. The exporter starts, and
prints its endpoint, on the server's first event.

Linux ignores `LD_PRELOAD` when a user other than root runs a program that has file capabilities, and the
packages give `plexdb_cql_server` `cap_ipc_lock`. Remove it to use the plugin, and raise `RLIMIT_MEMLOCK`
instead to keep io_uring:

```sh
sudo setcap -r /usr/bin/plexdb_cql_server
```

## Configuration

| Variable | Default | Description |
|---|---|---|
| `PLEXDB_OTLP_ENDPOINT` | `localhost:4317` | OTLP/gRPC collector endpoint |
| `PLEXDB_OTLP_INTERVAL_MS` | `10000` | Export interval in milliseconds |
| `PLEXDB_OTLP_SERVICE` | `plexdb` | `service.name` resource attribute |

## Building

Requires `libgrpc++-dev` and `libprotobuf-dev`. See `INSTALL.md` for details.

```sh
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C build
```

This links to the system's gRPC, so the plugin only runs where that gRPC version is installed. Release
builds link in a static gRPC instead:

```sh
./build_grpc.sh grpc-static
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=$PWD/grpc-static
ninja -C build
```
