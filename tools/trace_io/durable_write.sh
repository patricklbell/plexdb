#!/bin/bash
# Trace a small durable write workload: plexdb on a real filesystem under tracy-capture, driven by
# cassandra-stress, while sampling the block device and per-thread CPU (user vs kernel).
#
# usage: tools/trace_io/durable_write.sh <build_dir> <out_dir> <db_dir> [server flags...]
#   db_dir           must be on the storage under test (not tmpfs); it is wiped
#   env TRACY_TOOLS  dir with tracy-capture and tracy-csvexport matching the build's tracy
#   env DEV          block device backing db_dir (default: derived from db_dir)
#   env OPS THREADS  cassandra-stress op count / client threads (default 20000 / 2)
#   env STRESS       cassandra-stress command (default: write)
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
BUILD=$(realpath "$1"); OUT=$(realpath -m "$2"); DBDIR=$(realpath -m "$3"); shift 3
: "${TRACY_TOOLS:?set TRACY_TOOLS}"
OPS=${OPS:-20000}; THREADS=${THREADS:-2}; STRESS=${STRESS:-write}
PORT=${PORT:-19042}; TPORT=${TRACY_PORT:-18086}
rm -rf "$OUT" "$DBDIR"; mkdir -p "$OUT" "$DBDIR"
# NOCOW=1: btrfs nodatacow for the db dir (no data CoW, checksums or compression; still durable)
[ -n "${NOCOW:-}" ] && chattr +C "$DBDIR"
[ "$(stat -f -c %T "$DBDIR")" = tmpfs ] && { echo "db_dir is on tmpfs: not durable" >&2; exit 1; }
SRC=$(findmnt -n -o SOURCE -T "$DBDIR" | sed 's/\[.*//')
DEV=${DEV:-$(lsblk -no PKNAME "$SRC" | head -1)}
{ echo "db_dir: $DBDIR"; findmnt -T "$DBDIR"; lsattr -d "$DBDIR"; echo "dev: $DEV";
  for f in model; do echo "$f: $(cat /sys/block/$DEV/device/$f)"; done
  for f in scheduler nr_requests write_cache fua max_hw_sectors_kb; do echo "$f: $(cat /sys/block/$DEV/queue/$f)"; done
  echo "hw queues: $(ls /sys/block/$DEV/mq | wc -l)"; uname -r; } > "$OUT/env.txt"

TRACY_PORT=$TPORT "$BUILD/cql/plexdb_cql_server" "$DBDIR/db" -p "$PORT" "$@" > "$OUT/server.log" 2>&1 &
SP=$!
"$TRACY_TOOLS/tracy-capture" -o "$OUT/trace.tracy" -a 127.0.0.1 -p "$TPORT" -f > "$OUT/capture.log" 2>&1 &
CP=$!
for _ in $(seq 100); do grep -q listening "$OUT/server.log" && break; sleep 0.1; done

python3 "$HERE/disk_sample.py" "$DEV" "$OUT/disk.csv" 500 &
DSP=$!
( while kill -0 $SP 2>/dev/null; do echo "T $(date +%s%N)"; "$HERE/thread_cpu.sh" $SP; sleep 0.5; done ) > "$OUT/threads.txt" 2>/dev/null &
TCP=$!
cat /proc/$SP/stat > "$OUT/proc_stat_start.txt"
date +%s%N > "$OUT/t_start"; awk '{print $1}' /proc/uptime >> "$OUT/t_start"

docker run --rm --network host cassandra-stress-apache \
  cassandra-stress "$STRESS" n="$OPS" cl=ONE -rate threads="$THREADS" -node 127.0.0.1 -port native="$PORT" \
  > "$OUT/stress.log" 2>&1

date +%s%N > "$OUT/t_end"
cat /proc/$SP/stat > "$OUT/proc_stat_end.txt"; cat /proc/$SP/io > "$OUT/proc_io.txt"
"$HERE/thread_cpu.sh" $SP > "$OUT/threads_end.txt"
kill -INT $DSP; wait $DSP || true
kill -INT $SP; wait $SP || true; kill $TCP 2>/dev/null || true
wait $CP || true
ls -la "$DBDIR" > "$OUT/db_files.txt"
"$TRACY_TOOLS/tracy-csvexport" -s '|' "$OUT/trace.tracy" > "$OUT/zones.csv"
"$TRACY_TOOLS/tracy-csvexport" -u -s '|' "$OUT/trace.tracy" > "$OUT/events.csv"
tail -n 30 "$OUT/stress.log"
