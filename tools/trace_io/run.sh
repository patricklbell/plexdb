#!/bin/bash
# Run the server under tracy-capture while tools/trace_io/load.py drives distinct IO phases,
# then print per-phase wait breakdowns.
#
# usage: tools/trace_io/run.sh <build_dir> <out_dir> [requests_per_phase] [server flags...]
#   build_dir        a build configured with -DPLEXDB_ENABLE_TRACY_PROFILER=ON
#   env TRACY_TOOLS  dir containing tracy-capture and tracy-csvexport; build them from
#                    <build_dir>/_deps/tracy-src/{capture,csvexport} so the protocol matches
#   env PYTHON       python with cassandra-driver installed
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
BUILD=$(realpath "$1"); OUT=$(realpath -m "$2"); N=${3:-200}
shift $(( $# < 3 ? $# : 3 ))
: "${TRACY_TOOLS:?set TRACY_TOOLS}"; : "${PYTHON:=python3}"
PORT=${PORT:-19042}; TPORT=${TRACY_PORT:-18086}
rm -rf "$OUT"; mkdir -p "$OUT"
TRACY_PORT=$TPORT "$BUILD/cql/plexdb_cql_server" "$OUT/db" -p "$PORT" "$@" > "$OUT/server.log" 2>&1 &
SP=$!
"$TRACY_TOOLS/tracy-capture" -o "$OUT/trace.tracy" -a 127.0.0.1 -p "$TPORT" -f > "$OUT/capture.log" 2>&1 &
CP=$!
for _ in $(seq 50); do grep -q listening "$OUT/server.log" && break; sleep 0.1; done
"$PYTHON" "$HERE/load.py" "$PORT" "$N" | tee "$OUT/load.log"
kill -INT $SP; wait $SP || true; wait $CP || true
"$TRACY_TOOLS/tracy-csvexport" -s '|' "$OUT/trace.tracy" > "$OUT/zones.csv"
"$TRACY_TOOLS/tracy-csvexport" -u -s '|' "$OUT/trace.tracy" > "$OUT/events.csv"
python3 "$HERE/zstats.py" "$OUT/zones.csv" 25
python3 "$HERE/phases.py" "$OUT/events.csv"
