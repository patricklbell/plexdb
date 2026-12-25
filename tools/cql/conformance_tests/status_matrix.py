#!/usr/bin/env python3
"""Turn a conformance JUnit report into a status page and a shields.io badge.

usage: status_matrix.py <junit.xml> <out dir>
"""
import collections
import json
import os
import pathlib
import re
import sys
import xml.etree.ElementTree as ET

HERE = pathlib.Path(__file__).resolve().parent
CORE = "Queries, schema, types, indexes, transactions, roles"
OTHER = "Other"
# first match wins, tried against "<module> <skip reason>"
FEATURES = [
    ("User-defined functions", r"\.uf_|user-defined functions"),
    ("Materialized views", r"^view_|materialized views"),
    ("Vector search", r"^vector_|vector search"),
    ("Cassandra 6 features", r"Cassandra 6"),
    ("Compact storage", r"[Cc]ompact.storage|compact_table"),
]


def outcome(case):
    skipped = case.find("skipped")
    if skipped is not None:
        # pytest reports an xfail as a kind of skip
        return "xfail" if skipped.get("type") == "pytest.xfail" else "skip"
    if case.find("failure") is not None or case.find("error") is not None:
        return "fail"
    return "pass"


def feature(module, case, result):
    skipped = case.find("skipped")
    text = module + " " + (skipped.get("message") or "" if skipped is not None else "")
    fallback = OTHER if result == "skip" else CORE
    return next((name for name, pat in FEATURES if re.search(pat, text)), fallback)


def light(c):
    if c["fail"]:
        return "🔴"
    return "🟠" if c["skip"] else "🟢"


def main(report, out):
    # a test that fails and then errors in teardown is reported twice
    results = {}
    for case in ET.parse(report).iter("testcase"):
        module = case.get("classname").split("cassandra_tests.")[-1]
        key, result = (module, case.get("name")), outcome(case)
        if results.get(key, ("",))[0] != "fail":
            results[key] = (result, feature(module, case, result))
    if not results:
        sys.exit("no tests in report")

    rows = collections.defaultdict(collections.Counter)
    for result, name in results.values():
        rows[name][result] += 1
    total = sum(rows.values(), collections.Counter())
    ran = total["pass"] + total["fail"]

    local = {".".join(p.relative_to(HERE / "local_tests").with_suffix("").parts)
             for p in (HERE / "local_tests").rglob("*_test.py")}
    ported = sum(module in local for module, _ in results)
    ref = re.search(r"SCYLLA_REF:-(\w+)", (HERE / "run.sh").read_text())[1]

    repo = "https://github.com/" + os.environ.get("GITHUB_REPOSITORY", "patricklbell/plexdb")
    sha, run = os.environ.get("GITHUB_SHA", ""), os.environ.get("GITHUB_RUN_ID", "")
    measured = f" Results are from commit [`{sha[:7]}`]({repo}/commit/{sha}) ([CI log]({repo}/actions/runs/{run}))." if sha and run else ""

    lines = [
        "# PlexDB status", "",
        "## CQL conformance", "",
        "The tests are [Apache Cassandra](https://github.com/apache/cassandra)'s own unit tests. "
        "[ScyllaDB](https://github.com/scylladb/scylladb) translated them from Java to Python, and PlexDB runs "
        f"[ScyllaDB's files](https://github.com/scylladb/scylladb/tree/{ref}/test/cqlpy/cassandra_tests) unmodified. "
        f"{ported} of the {len(results)} tests are not in ScyllaDB's set and are "
        f"[translated here]({repo}/tree/master/tools/cql/conformance_tests/local_tests).{measured}", "",
        "| | Feature | Passed | Failed | Expected failures | Skipped |",
        "|-|---------|-------:|-------:|------------------:|--------:|",
    ]
    for name in [CORE] + [n for n, _ in FEATURES] + [OTHER]:
        if c := rows.get(name):
            lines.append(f"| {light(c)} | {name} | {c['pass']} | {c['fail']} | {c['xfail']} | {c['skip']} |")
    lines += [
        "", "🟢 no failures · 🟠 some skipped · 🔴 some failed", "",
        "Expected failures also fail on ScyllaDB.",
    ]

    out = pathlib.Path(out)
    out.mkdir(parents=True, exist_ok=True)
    (out / "README.md").write_text("\n".join(lines) + "\n")
    (out / "badge.json").write_text(json.dumps({
        "schemaVersion": 1,
        "label": "CQL conformance",
        "message": f"{total['pass']}/{ran} passing, {total['xfail']} xfail, {total['skip']} skipped",
        "color": "red" if total["fail"] else "brightgreen",
    }) + "\n")


if __name__ == "__main__":
    main(*sys.argv[1:])
