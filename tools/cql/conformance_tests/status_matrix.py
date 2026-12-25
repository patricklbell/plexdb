#!/usr/bin/env python3
"""Turn a conformance JUnit report into a feature matrix and a shields.io badge.

usage: status_matrix.py <junit.xml> <out dir>
"""
import collections
import json
import pathlib
import re
import sys
import xml.etree.ElementTree as ET

# first match wins, tried against the module path below cassandra_tests
FEATURES = [
    ("Materialized views", r"^view_"),
    ("Vector type and search", r"vector"),
    ("User-defined functions", r"\.uf_"),
    ("Constraints", r"^constraints\."),
    ("CREATE TABLE LIKE", r"createlike"),
    ("Comments and security labels", r"security_label"),
    ("Compact storage", r"compact_(storage|table)"),
    ("Roles and permissions", r"^auth\.|role_syntax|super_users"),
    ("Lightweight transactions", r"if_condition"),
    ("JSON", r"json"),
    ("Secondary indexes", r"index_test|secondary_index|index_query"),
    ("Aggregates and GROUP BY", r"aggregation|group_by"),
    ("Native functions", r"^functions\.|term_selection"),
    ("Collections", r"collections_test"),
    ("Tuples and user-defined types", r"tuple|user_types"),
    ("Counters and static columns", r"counters|static_columns"),
    ("Timestamps and TTL", r"timestamp|ttl|time_sort"),
    ("Batches", r"batch_test"),
    ("Paging", r"paging"),
    ("SELECT", r"operations\.select_|simple_query"),
    ("INSERT, UPDATE and DELETE", r"insert|update_test|delete_test|truncate|tombstone|remove_cell"),
    ("Schema changes", r"alter|create|drop|use_test"),
]
OTHER = "Other"


def outcome(case):
    skipped = case.find("skipped")
    if skipped is not None:
        # pytest reports an xfail as a kind of skip
        return "xfail" if skipped.get("type") == "pytest.xfail" else "skip"
    if case.find("failure") is not None or case.find("error") is not None:
        return "fail"
    return "pass"


def status(c):
    if c["fail"]:
        return "🟡 partial" if c["pass"] else "❌ failing"
    if c["skip"] > c["pass"] + c["xfail"]:
        return "⏭️ mostly skipped" if c["pass"] else "⏭️ skipped"
    return "✅ passing" if c["pass"] else "⚠️ expected failures"


def main(report, out):
    # a test that fails and then errors in teardown is reported twice
    results = {}
    for case in ET.parse(report).iter("testcase"):
        module = case.get("classname").split("cassandra_tests.")[-1]
        key, new = (module, case.get("name")), outcome(case)
        results[key] = "fail" if "fail" in (new, results.get(key)) else new
    if not results:
        sys.exit("no tests in report")

    rows = collections.defaultdict(collections.Counter)
    for (module, _), result in results.items():
        name = next((n for n, pat in FEATURES if re.search(pat, module)), OTHER)
        rows[name][result] += 1
    total = sum(rows.values(), collections.Counter())
    ran = total["pass"] + total["fail"]
    percent = 100 * total["pass"] // max(ran, 1)

    lines = [
        "# CQL conformance", "",
        f"{total['pass']} of {ran} tests run pass ({percent}%); {total['xfail']} more are expected failures "
        f"and {total['skip']} are skipped.", "",
        "Expected failures are tests marked `xfail` upstream because ScyllaDB fails them; plexdb fails them too.", "",
        "| Feature | Status | Pass | Fail | Expected failures | Skipped |",
        "|---------|--------|-----:|-----:|------------------:|--------:|",
    ]
    for name in [n for n, _ in FEATURES] + [OTHER]:
        if c := rows.get(name):
            lines.append(f"| {name} | {status(c)} | {c['pass']} | {c['fail']} | {c['xfail']} | {c['skip']} |")

    out = pathlib.Path(out)
    out.mkdir(parents=True, exist_ok=True)
    (out / "README.md").write_text("\n".join(lines) + "\n")
    (out / "badge.json").write_text(json.dumps({
        "schemaVersion": 1,
        "label": "CQL conformance",
        "message": f"{total['pass']}/{ran} passing, {total['xfail']} xfail, {total['skip']} skipped",
        "color": "brightgreen" if percent >= 90 else "yellow" if percent >= 40 else "orange",
    }) + "\n")


if __name__ == "__main__":
    main(*sys.argv[1:])
