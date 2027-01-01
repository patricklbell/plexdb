# trace_io

Answers questions about a [Tracy](https://github.com/wolfpld/tracy) trace from the command line. It reports times and draws no conclusions.

## Get events.csv

From a trace you have: `tracy-csvexport -u -s '|' trace.tracy > events.csv`.

To record one, from the repository root, with Tracy's tools built from the source the server uses:

```sh
cmake -S . -B build/tracy -G Ninja -DCMAKE_BUILD_TYPE=Release -DPLEXDB_ENABLE_TRACY_PROFILER=ON
ninja -C build/tracy plexdb_cql_server
for tool in capture csvexport; do
  cmake -S build/tracy/_deps/tracy-src/$tool -B build/tracy/$tool -DCMAKE_BUILD_TYPE=Release
  cmake --build build/tracy/$tool -j
done
mkdir -p build/tracy/tools && cp build/tracy/capture/tracy-capture build/tracy/csvexport/tracy-csvexport build/tracy/tools
export TRACY_TOOLS=$PWD/build/tracy/tools

tools/trace_io/capture.sh build/tracy/cql/plexdb_cql_server out/run1 <any load command>
```

The load command finds the server on `$PORT` (19042). `out/run1` must not exist. `DB` places the database elsewhere, `SERVER_ARGS` adds server flags.

## Ask

```sh
cd tools/trace_io
uv run trace-io zones events.csv                                 # every zone: count, durations, share of time active
uv run trace-io zones events.csv 'wal::|io::' --during checkpoint  # matching zones, while a checkpoint runs
uv run trace-io overlap events.csv epoll_wait io::file_          # time in each alone, both and neither
```

Patterns are regular expressions. `--during`, `--start` and `--end` narrow the window of either command.

- `sum` adds up concurrent events, so it can exceed the window; `active` counts time once.
- Two zones active at once does not mean one waits for the other.
- Tracing adds time to short zones.

Tests: `uv run python -m unittest discover tests`.
