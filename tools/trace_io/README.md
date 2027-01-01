# trace_io

Shows where plexdb spends time on file I/O, from [Tracy](https://github.com/wolfpld/tracy) traces.

## Setup

From the repository root, build the server with tracing, and Tracy's tools from the same source so that their versions match:

```sh
cmake -S . -B build/tracy -G Ninja -DCMAKE_BUILD_TYPE=Release -DPLEXDB_ENABLE_TRACY_PROFILER=ON
ninja -C build/tracy plexdb_cql_server
for tool in capture csvexport; do
  cmake -S build/tracy/_deps/tracy-src/$tool -B build/tracy/$tool -DCMAKE_BUILD_TYPE=Release
  cmake --build build/tracy/$tool -j
done
mkdir -p build/tracy/tools && cp build/tracy/capture/tracy-capture build/tracy/csvexport/tracy-csvexport build/tracy/tools
export TRACY_TOOLS=$PWD/build/tracy/tools
```

## Get the CSVs

Either capture script writes them to `<out_dir>`, which it **wipes first**. Extra arguments go to the server, e.g. `--sync-io`.

| script | load | needs |
|---|---|---|
| `capture_phases.sh <build_dir> <out_dir> [requests] [server flags]` | small distinct phases: inserts, selects, pipelined, many connections, scan | |
| `capture_writes.sh <build_dir> <out_dir> <db_dir> [server flags]` | `cassandra-stress`; also samples the disk | docker image `cassandra-stress-apache`, from `tools/cql/cassandra_stress`; `<db_dir>`, **also wiped**, on the disk to test |

`capture_writes.sh` reads `OPS`, `THREADS`, `STRESS` (`write`, `read`, ...), `DEV` (the block device) and `NOCOW=1` (btrfs without copy on write) from the environment.

From a trace you already have:

```sh
$TRACY_TOOLS/tracy-csvexport -u -s '|' trace.tracy > events.csv   # every event
$TRACY_TOOLS/tracy-csvexport -s '|' trace.tracy > zones.csv       # totals per zone
```

## Read them

```sh
cd tools/trace_io
uv run trace-io bottleneck events.csv   # start here: CPU, file I/O or the clients?
```

| command | input | shows |
|---|---|---|
| `bottleneck` | `events.csv` | whether the event loop runs, waits for the disk, or waits for clients |
| `commits` | `events.csv` | where a durable write spends its time |
| `phases` | `events.csv` | waits in each phase of `capture_phases.sh` |
| `zones` | `zones.csv` | the zones with the most total time |
| `disk` | `disk.csv` | what the block device did |
| `sync-probe` | a directory and its device | cost of a write and sync without plexdb |

`uv run trace-io <command> --help` lists the options. Tests: `uv run python -m unittest discover tests`.
