#!/usr/bin/env bash
# run.sh — fetch ScyllaDB CQL tests and run them against a local cql instance.
#
# The tests come from scylladb/scylladb's test/cqlpy/cassandra_tests/ directory,
# which contains Apache Cassandra CQL tests ported to Python+pytest. Only a
# compatibility shim (conftest.py, porting.py, util.py) is local; the actual
# test content is fetched verbatim from the upstream repository.
#
# Usage:
#   ./tools/cql/conformance_tests/run.sh [options]
#     -b <path>    plexdb_cql_server binary                          (default: ./build/cql/plexdb_cql_server)
#     -p <path>    plugin .so                                        (default: empty)
#     -P <port>    native protocol port                              (default: 9042)
#     -r <ref>     scylladb git ref/tag/commit                       (default: pinned commit, see SCYLLA_REF below)
#     -t <expr>    pytest -k expression                              (default: run all)
#     -x           stop on first failure                             (pytest -x)
#     -l           list tests only                                   (pytest --collect-only)
#     -L <dir>     write per-session server log to <dir>/server.log
#     -m <file>    fail if a listed test regresses                   (default: none)
#     -o <file>    write passing test IDs to <file> (gen mustpass)   (default: none)
#     -s <file>    skiplist (deselect permissive-parser tests)       (default: tools/cql/conformance_tests/skiplist.txt)
#     -A           attach to an already-running server at -P/host instead of
#                  spawning/managing one (no auto-restart on crash); use to
#                  debug a test against a server started under a debugger.
#                  Incompatible with -b/-p/-L/-V.
#     -h           show this help
#
# Environment:
#   CQL_TEST_HOST    override contact point (default: 127.0.0.1)
#   CQL_TEST_PORT    override port          (default: value of -P)
#   SCYLLA_REF       same as -r

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/../../.." && pwd)"

BINARY="${BINARY:-$ROOT_DIR/build/cql/plexdb_cql_server}"
PLUGINS=()
PORT="${PORT:-9042}"
# @note pinned rather than master: mustpass.txt is only meaningful against the
# test content it was generated from, and upstream restructures these files
# (e.g. porting.py later imports modules outside cassandra_tests/). Bump
# deliberately and regenerate mustpass.txt in the same change.
SCYLLA_REF="${SCYLLA_REF:-02c631fa03c816a9fd581bbee330259668e821c6}"
PYTEST_K=""
PYTEST_EXTRA=""
LIST_ONLY=false
LOG_DIR=""
MUSTPASS_FILE=""
OUTPUT_MUSTPASS=""
SKIPLIST_FILE="$SCRIPT_DIR/skiplist.txt"

VALGRIND=false
ATTACH=false
BINARY_SET=false
PLUGINS_SET=false
LOG_DIR_SET=false
while getopts "b:p:P:r:t:m:o:s:xlL:VAh" opt; do
    case "$opt" in
        b) BINARY="$OPTARG"; BINARY_SET=true ;;
        p) PLUGINS+=("$OPTARG"); PLUGINS_SET=true ;;
        P) PORT="$OPTARG" ;;
        r) SCYLLA_REF="$OPTARG" ;;
        t) PYTEST_K="$OPTARG" ;;
        m) MUSTPASS_FILE="$OPTARG" ;;
        o) OUTPUT_MUSTPASS="$OPTARG" ;;
        s) SKIPLIST_FILE="$OPTARG" ;;
        x) PYTEST_EXTRA="$PYTEST_EXTRA -x" ;;
        l) LIST_ONLY=true ;;
        L) LOG_DIR="$OPTARG"; LOG_DIR_SET=true ;;
        V) VALGRIND=true ;;
        A) ATTACH=true ;;
        h)
            sed -n '2,31p' "$0" | sed 's/^# \?//'
            exit 0
            ;;
        *) exit 1 ;;
    esac
done

HOST="${CQL_TEST_HOST:-127.0.0.1}"
PORT="${CQL_TEST_PORT:-$PORT}"

if [ "$ATTACH" = true ]; then
    if [ "$BINARY_SET" = true ] || [ "$PLUGINS_SET" = true ] || [ "$LOG_DIR_SET" = true ] || [ "$VALGRIND" = true ]; then
        echo "error: -A (attach) is incompatible with -b/-p/-L/-V — those only apply to a server this script spawns" >&2
        exit 1
    fi
fi

# ── Valgrind (memcheck) ───────────────────────────────────────────────────
# -V wraps the server in valgrind. The harness restarts the server on a detected
# crash, so each server process logs to its own vg.<pid>.log; after the run we scan
# them all and fail if any real error remains (known false positives are suppressed).
VG_LOG_DIR=""
if [ "$VALGRIND" = true ]; then
    command -v valgrind >/dev/null || { echo "error: -V requires valgrind on PATH" >&2; exit 1; }
    VG_LOG_DIR="$(mktemp -d /tmp/plexdb_cql_vg_XXXXXX)"
    VG_WRAPPER="$(mktemp /tmp/plexdb_cql_vgwrap_XXXXXX.sh)"
    cat > "$VG_WRAPPER" <<EOF
#!/bin/bash
exec valgrind \\
    --error-exitcode=0 \\
    --track-origins=yes \\
    --num-callers=25 \\
    --suppressions="$SCRIPT_DIR/valgrind.supp" \\
    --log-file="$VG_LOG_DIR/vg.%p.log" \\
    "$BINARY" "\$@"
EOF
    chmod +x "$VG_WRAPPER"
    BINARY="$VG_WRAPPER"
    echo "Valgrind enabled — server runs under memcheck (logs: $VG_LOG_DIR)"
fi

# Scan valgrind logs; echoes a summary and returns non-zero if any error remains.
check_valgrind() {
    [ "$VALGRIND" = true ] || return 0
    local errs
    errs=$(grep -hc 'ERROR SUMMARY: [1-9]' "$VG_LOG_DIR"/vg.*.log 2>/dev/null | awk '{s+=$1} END{print s+0}')
    if [ "${errs:-0}" -gt 0 ]; then
        echo ""
        echo "VALGRIND ERRORS — memcheck reported issues in $errs server process(es):"
        grep -h -A12 'Invalid read\|Invalid write\|uninitialised\|Mismatched free\|Invalid free' "$VG_LOG_DIR"/vg.*.log 2>/dev/null | head -80
        return 1
    fi
    echo ""
    echo "Valgrind OK — no memcheck errors."
    return 0
}

# ── Fetch ScyllaDB tests ──────────────────────────────────────────────────
TESTS_DIR="$SCRIPT_DIR/scylla_cql_tests"
STAMP="$TESTS_DIR/.ref"

fetch_tests() {
    local ref="$1"
    local api_url="https://api.github.com/repos/scylladb/scylladb/git/trees/${ref}?recursive=1"
    local base_url="https://raw.githubusercontent.com/scylladb/scylladb/${ref}"

    echo "Fetching ScyllaDB CQL tests (ref: ${ref})..."
    rm -rf "$TESTS_DIR"
    mkdir -p "$TESTS_DIR/cassandra_tests"

    # Mirror the ENTIRE upstream test/cqlpy/cassandra_tests/ tree (root files,
    # functions/, validation/operations/, validation/entities/, __init__.py's)
    # instead of hardcoding a file list. Relative imports in upstream files
    # (from .porting import *, from ...porting import *) depend on the exact
    # nesting depth, so mirroring 1:1 is what keeps them resolvable -- and it
    # means new upstream files show up automatically on the next fetch.
    python3 - "$api_url" "$base_url" "$TESTS_DIR/cassandra_tests" <<'PYEOF2'
import json, os, sys, urllib.request

api_url, base_url, dest = sys.argv[1], sys.argv[2], sys.argv[3]
prefix = "test/cqlpy/cassandra_tests/"

# unauthenticated API calls share a small per-IP limit, which CI runners exhaust
headers = {"Authorization": f"Bearer {os.environ['GITHUB_TOKEN']}"} if os.environ.get("GITHUB_TOKEN") else {}
with urllib.request.urlopen(urllib.request.Request(api_url, headers=headers)) as r:
    tree = json.load(r)["tree"]

paths = sorted(
    t["path"] for t in tree
    if t["type"] == "blob" and t["path"].startswith(prefix)
    and not t["path"].endswith("/README")
)
for path in paths:
    rel = path[len(prefix):]
    out = os.path.join(dest, rel)
    os.makedirs(os.path.dirname(out), exist_ok=True)
    urllib.request.urlretrieve(f"{base_url}/{path}", out)

print(f"Mirrored {len(paths)} files from upstream cassandra_tests/")
PYEOF2

    # __init__.py for the parent package (test.cqlpy equivalent -- upstream
    # has no file at this level since it's above cassandra_tests/)
    touch "$TESTS_DIR/__init__.py"

    echo "$ref" > "$STAMP"
    echo "Tests fetched."
}

# Fetch if ref changed or not present
if [ ! -f "$STAMP" ] || [ "$(cat "$STAMP")" != "$SCYLLA_REF" ]; then
    fetch_tests "$SCYLLA_REF"
else
    echo "Using cached ScyllaDB tests (ref: $SCYLLA_REF)"
fi

cp "$SCRIPT_DIR/conftest.py" "$TESTS_DIR/conftest.py"
cp "$SCRIPT_DIR/../../conformance_common/server_crash.py" "$TESTS_DIR/server_crash.py"
cp "$SCRIPT_DIR/util.py"     "$TESTS_DIR/util.py"
cp "$SCRIPT_DIR/nodetool.py" "$TESTS_DIR/nodetool.py"
cp "$SCRIPT_DIR/test_materialized_view.py" "$TESTS_DIR/test_materialized_view.py"
if [ -f "$SKIPLIST_FILE" ]; then
    cp "$SKIPLIST_FILE" "$TESTS_DIR/skiplist.txt"
fi

# Locally-authored ports of upstream Java tests that ScyllaDB never ported
# (tools/cql/conformance_tests/local_tests/). Merged in after the upstream mirror so they
# survive every fetch instead of being wiped by fetch_tests()'s rm -rf.
if [ -d "$SCRIPT_DIR/local_tests" ]; then
    cp -r "$SCRIPT_DIR/local_tests/." "$TESTS_DIR/cassandra_tests/"
fi
echo "Installed shims."

# ── Python venv ───────────────────────────────────────────────────────────
VENV="$SCRIPT_DIR/.venv"
if [ ! -d "$VENV" ]; then
    echo "Creating venv with Python 3.12 via uv..."
    uv venv --python 3.12 "$VENV"
fi
# shellcheck disable=SC1091
source "$VENV/bin/activate"
uv pip install -U pip setuptools wheel
uv pip install --no-build-isolation cassandra-driver
uv pip install pytest

# ── List mode ─────────────────────────────────────────────────────────────
# The parent of .scylla_tests/ must be on sys.path so that the package
# (whose __init__.py lives at .scylla_tests/__init__.py) is importable.
PARENT_OF_TESTS="$(dirname "$TESTS_DIR")"

if $LIST_ONLY; then
    echo ""
    python3 -m pytest "$TESTS_DIR/cassandra_tests/" \
        --collect-only -q \
        --continue-on-collection-errors \
        --override-ini="pythonpath=$PARENT_OF_TESTS" \
        --rootdir="$TESTS_DIR" \
        --confcutdir="$TESTS_DIR" \
        -c "$SCRIPT_DIR/pytest.ini" \
        ${PYTEST_K:+-k "$PYTEST_K"} \
        2>&1 || true
    exit 0
fi

# ── Run tests ─────────────────────────────────────────────────────────────
echo ""
echo "════════════════════════════════════════════════════════════"
echo "  CQL Conformance Tests (scylladb ref: ${SCYLLA_REF})"
echo "  Server: ${HOST}:${PORT}"
if [ "$ATTACH" = true ]; then
echo "  Mode:   attaching to an already-running server (no lifecycle management)"
elif [ -n "$LOG_DIR" ]; then
echo "  Logs:   ${LOG_DIR}/server.log"
fi
echo "════════════════════════════════════════════════════════════"
echo ""

PLUGIN_ARGS=()
for p in "${PLUGINS[@]}"; do
    PLUGIN_ARGS+=(--plugin "$p")
done

SERVER_ARGS=(--binary "$BINARY" "${PLUGIN_ARGS[@]}" ${LOG_DIR:+--log-dir "$LOG_DIR"})
if [ "$ATTACH" = true ]; then
    SERVER_ARGS=()
fi

run_pytest() {
    local cmd=(
        python3 -m pytest
        "$TESTS_DIR/cassandra_tests/"
        --host "$HOST"
        --port "$PORT"
        "${SERVER_ARGS[@]}"
        --continue-on-collection-errors
        "--override-ini=pythonpath=$PARENT_OF_TESTS"
        "--rootdir=$TESTS_DIR"
        "--confcutdir=$TESTS_DIR"
        -c "$SCRIPT_DIR/pytest.ini"
        -v
        --tb=short
    )
    if [[ -n "$PYTEST_K" ]]; then
        cmd+=(-k "$PYTEST_K")
    fi
    if [[ -n "$PYTEST_EXTRA" ]]; then
        # shellcheck disable=SC2206
        cmd+=($PYTEST_EXTRA)
    fi

    printf ' %q' "${cmd[@]}"
    printf '\n'

    "${cmd[@]}"
}

if [ -n "$MUSTPASS_FILE" ] || [ -n "$OUTPUT_MUSTPASS" ]; then
    MUSTPASS_TMP="$(mktemp /tmp/plexdb_cql_pytest_XXXXXX.txt)"
    set +e
    run_pytest 2>&1 | tee "$MUSTPASS_TMP"
    set -e
    python3 - "$MUSTPASS_TMP" "${OUTPUT_MUSTPASS}" "${MUSTPASS_FILE}" "${PYTEST_K:+filtered}" <<'PYEOF'
import sys, re
from datetime import datetime

def strip_ansi(s):
    return re.sub(r'\x1b\[[0-9;]*[mGKHF]', '', s)

output_file = sys.argv[1]
output_mustpass = sys.argv[2] if sys.argv[2] else None
mustpass_file  = sys.argv[3] if sys.argv[3] else None
# with a -k filter, mustpass tests outside the filter legitimately don't run
filtered = bool(sys.argv[4]) if len(sys.argv) > 4 else False

results = {}
with open(output_file) as f:
    for line in f:
        line = strip_ansi(line).rstrip()
        m = re.match(
            r'^(.+?)\s+(PASSED|FAILED|ERROR|SKIPPED|XFAIL|XPASS|XFAILED|XPASSED)'
            r'(?:\s+\[[\s\d%]+\])?\s*$', line)
        if m:
            results[m.group(1).strip()] = m.group(2)

exit_code = 0

if output_mustpass:
    # an xpass is a pass of a test ScyllaDB fails, so it guards against regressions too
    passing = sorted(nid for nid, st in results.items() if st in ('PASSED', 'XPASS', 'XPASSED'))
    with open(output_mustpass, 'w') as f:
        f.write('# Mustpass list — tests that must pass to prevent regressions.\n')
        f.write('# Generated: ' + datetime.now().strftime('%Y-%m-%d') + '\n')
        f.write('# Regenerate: tools/cql/conformance_tests/run.sh -o tools/cql/conformance_tests/mustpass.txt\n#\n')
        for nid in passing:
            f.write(nid + '\n')
    print(f'Wrote {len(passing)} passing tests to {output_mustpass}')

if mustpass_file:
    try:
        with open(mustpass_file) as f:
            mustpass = [l.strip() for l in f if l.strip() and not l.startswith('#')]
    except FileNotFoundError:
        print(f'Warning: mustpass file not found: {mustpass_file}', file=sys.stderr)
        mustpass = []

    regressions = [(nid, results[nid]) for nid in mustpass if results.get(nid) in ('FAILED', 'ERROR', 'XFAIL', 'XFAILED')]
    # a mustpass test that was never collected (e.g. its module failed to import) is a regression too
    if not filtered:
        regressions += [(nid, 'NOT RUN') for nid in mustpass if nid not in results]

    if regressions:
        print(f'\nMUSTPASS REGRESSIONS — {len(regressions)} test(s) that must pass have failed:')
        for nid, st in regressions:
            print(f'  {st}: {nid}')
        exit_code = 1
    else:
        checked = sum(1 for nid in mustpass if nid in results)
        print(f'\nMustpass OK ({checked}/{len(mustpass)} verified in this run)')

sys.exit(exit_code)
PYEOF
    MUSTPASS_EXIT=$?
    rm -f "$MUSTPASS_TMP"
    check_valgrind || MUSTPASS_EXIT=1
    exit $MUSTPASS_EXIT
else
    set +e
    run_pytest
    RC=$?
    set -e
    check_valgrind || RC=1
    exit $RC
fi
