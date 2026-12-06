#!/usr/bin/env python3
"""Renders cql/engine/schema/templates/builtin_tables.cppm.jinja from cql/codegen/system_tables.json
into cql/engine/schema/generated/builtin_tables.cppm: the built-in keyspaces and tables, with
Cassandra's table ids, and the table options with their defaults and bounds.

Usage: python3 generate.py   (run from anywhere; paths are relative to this file)
Requires: jinja2 (pip install -r requirements.txt). Not a build dependency: the output is checked
in; re-run this script after editing system_tables.json or the template.
"""
import hashlib
import json
import shutil
import subprocess
from dataclasses import dataclass
from pathlib import Path

from jinja2 import Environment, FileSystemLoader

ROOT = Path(__file__).resolve().parent
CQL_ROOT = ROOT.parent
SYSTEM_TABLES_PATH = ROOT / "system_tables.json"
TEMPLATE_PATH = CQL_ROOT / "engine" / "schema" / "templates" / "builtin_tables.cppm.jinja"
OUTPUT_PATH = CQL_ROOT / "engine" / "schema" / "generated" / "builtin_tables.cppm"

GENERATED_HEADER = """\
// GENERATED FILE — do not edit by hand.
// Produced by cql/codegen/generate.py from cql/codegen/{spec}.
// Re-run that script after editing the spec; do not hand-patch this file.
"""


@dataclass
class BuiltinColumn:
    name: str
    type: str
    role: str  # PartitionKey, Clustering or Regular
    position: int  # key position; 0 for a regular column
    descending: bool


@dataclass
class BuiltinTable:
    keyspace: str
    name: str
    generated: bool
    id: list[int]
    columns: list[BuiltinColumn]


def cassandra_table_id(keyspace: str, table: str) -> list[int]:
    """Cassandra's id for a system table: the version-3 (MD5) UUID of the keyspace name followed by
    the table name, with no namespace (java.util.UUID.nameUUIDFromBytes)."""
    digest = bytearray(hashlib.md5((keyspace + table).encode()).digest())
    digest[6] = (digest[6] & 0x0F) | 0x30
    digest[8] = (digest[8] & 0x3F) | 0x80
    return list(digest)


def parse_builtin_table(raw: dict) -> BuiltinTable:
    partition = raw["partition_key"]
    clustering = [c.split(" ")[0] for c in raw.get("clustering", [])]
    descending = {c.split(" ")[0] for c in raw.get("clustering", []) if c.endswith(" DESC")}
    columns = []
    for name, type_text in raw["columns"]:
        if name in partition:
            role, position = "PartitionKey", partition.index(name)
        elif name in clustering:
            role, position = "Clustering", clustering.index(name)
        else:
            role, position = "Regular", 0
        columns.append(BuiltinColumn(name, type_text, role, position, name in descending))
    names = [c.name for c in columns]
    assert len(set(names)) == len(names), f"{raw['keyspace']}.{raw['name']}: duplicate column"
    assert all(k in names for k in partition + clustering), f"{raw['keyspace']}.{raw['name']}: key names an unknown column"
    assert raw["source"] in ("stored", "generated")
    return BuiltinTable(raw["keyspace"], raw["name"], raw["source"] == "generated", cassandra_table_id(raw["keyspace"], raw["name"]), columns)


@dataclass
class TableOption:
    name: str
    column: int  # slot in system_schema.tables
    text: str
    number: float
    pairs: list[str]  # a map default, flattened key, value, key, value...
    min: float | None
    max: float | None
    min_exclusive: bool
    class_package: str


def parse_table_option(raw: dict, tables_columns: list[BuiltinColumn]) -> TableOption:
    names = [c.name for c in tables_columns]
    assert raw["name"] in names, f"table option {raw['name']} is not a column of system_schema.tables"
    default = raw["default"]
    assert "min" not in raw or "above" not in raw, f"{raw['name']}: give min or above, not both"
    return TableOption(
        name=raw["name"],
        column=names.index(raw["name"]),
        text=default if isinstance(default, str) else "",
        number=float(default) if isinstance(default, (bool, int, float)) else 0.0,
        pairs=[s for kv in default.items() for s in kv] if isinstance(default, dict) else [],
        min=raw.get("min", raw.get("above")),
        max=raw.get("max"),
        min_exclusive="above" in raw,
        class_package=raw.get("class_package", ""),
    )


def builtin_tables_context() -> dict:
    spec = json.loads(SYSTEM_TABLES_PATH.read_text())
    tables = [parse_builtin_table(t) for t in spec["tables"]]
    keyspaces = spec["keyspaces"]
    known = {k["name"] for k in keyspaces}
    assert all(t.keyspace in known for t in tables), "a table names an unknown keyspace"
    schema_tables = next(t for t in tables if t.keyspace == "system_schema" and t.name == "tables")
    return dict(
        keyspaces=keyspaces,
        reserved_keyspaces=spec["reserved_keyspaces"],
        tables=tables,
        tables_by_keyspace={k["name"]: [(i, t) for i, t in enumerate(tables) if t.keyspace == k["name"]] for k in keyspaces},
        table_options=[parse_table_option(o, schema_tables.columns) for o in spec["table_options"]["options"]],
        obsolete_table_options=spec["table_options"]["obsolete"],
    )


def main() -> None:
    env = Environment(
        loader=FileSystemLoader(str(TEMPLATE_PATH.parent)),
        trim_blocks=True,
        lstrip_blocks=True,
        keep_trailing_newline=True,
    )
    context = dict(header=GENERATED_HEADER.format(spec=SYSTEM_TABLES_PATH.name), **builtin_tables_context())
    rendered = env.get_template(TEMPLATE_PATH.name).render(**context)
    OUTPUT_PATH.parent.mkdir(parents=True, exist_ok=True)
    OUTPUT_PATH.write_text(rendered)
    clang_format = shutil.which("clang-format")
    if clang_format:
        subprocess.run([clang_format, "-i", str(OUTPUT_PATH)], check=True)
    print(f"Wrote {OUTPUT_PATH}{'' if clang_format else ' (clang-format not found, left unformatted)'}")


if __name__ == "__main__":
    main()
