#!/bin/bash
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
BUILD=$(realpath "$1"); OUT=$(realpath -m "$2"); N=${3:-200}
shift $(( $# < 3 ? $# : 3 ))
: "${TRACY_TOOLS:?set TRACY_TOOLS}"
trace_io() { uv run --quiet --project "$HERE" --extra load trace-io "$@"; }
PORT=${PORT:-19042}; TPORT=${TRACY_PORT:-18086}
rm -rf "$OUT"; mkdir -p "$OUT"
TRACY_PORT=$TPORT "$BUILD/cql/plexdb_cql_server" "$OUT/db" -p "$PORT" "$@" > "$OUT/server.log" 2>&1 &
SP=$!
"$TRACY_TOOLS/tracy-capture" -o "$OUT/trace.tracy" -a 127.0.0.1 -p "$TPORT" -f > "$OUT/capture.log" 2>&1 &
CP=$!
for _ in $(seq 50); do grep -q listening "$OUT/server.log" && break; sleep 0.1; done
trace_io load "$PORT" --requests "$N" | tee "$OUT/load.log"
kill -INT $SP; wait $SP || true; wait $CP || true
"$TRACY_TOOLS/tracy-csvexport" -s '|' "$OUT/trace.tracy" > "$OUT/zones.csv"
"$TRACY_TOOLS/tracy-csvexport" -u -s '|' "$OUT/trace.tracy" > "$OUT/events.csv"
trace_io zones "$OUT/zones.csv" -n 25
trace_io phases "$OUT/events.csv"
