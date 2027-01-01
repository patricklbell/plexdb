#!/bin/bash
set -eu
[ $# -ge 3 ] || { echo "usage: $0 <server> <out_dir> <load command...>" >&2; exit 2; }
: "${TRACY_TOOLS:?set TRACY_TOOLS}"
SERVER=$(realpath "$1"); OUT=$(realpath -m "$2"); shift 2
export PORT=${PORT:-19042} TRACY_PORT=${TRACY_PORT:-18086}
mkdir -p "$(dirname "$OUT")"; mkdir "$OUT"
# shellcheck disable=SC2086
"$SERVER" "${DB:-$OUT/db}" -p "$PORT" ${SERVER_ARGS:-} > "$OUT/server.log" 2>&1 &
SERVER_PID=$!
trap 'kill $SERVER_PID $CAPTURE_PID 2>/dev/null || true' EXIT
"$TRACY_TOOLS/tracy-capture" -o "$OUT/trace.tracy" -a 127.0.0.1 -p "$TRACY_PORT" > "$OUT/capture.log" 2>&1 &
CAPTURE_PID=$!
for _ in $(seq 100); do grep -q listening "$OUT/server.log" && break; sleep 0.1; done
STATUS=0; "$@" || STATUS=$?
kill -INT $SERVER_PID; wait $SERVER_PID || true; wait $CAPTURE_PID || true
"$TRACY_TOOLS/tracy-csvexport" -u -s '|' "$OUT/trace.tracy" > "$OUT/events.csv"
echo "$OUT/events.csv"
exit $STATUS
