#!/usr/bin/env python3
"""Draw a baseline as benchmark.svg and append its summary to the status page.

usage: report.py <baseline.json> <out dir>
"""
import json
import pathlib
import sys

NAMES = {"plexdb": "PlexDB", "cassandra": "Cassandra"}
WORKLOADS = ["write", "read"]
PANELS = [("Throughput (ops/s, higher is better)", "ops_per_sec", "{:,.0f}"),
          ("p99 latency (ms, lower is better)", "p99", "{:.2f}")]

STYLE = """
text { font: 13px system-ui, sans-serif; fill: #666666 }
.title { font-weight: 600; fill: #191919 }
.value { fill: #191919 }
.bg { fill: #ffffff }
.axis { stroke: #c2c2c2 }
.plexdb { fill: #257de0 }
.cassandra { fill: #f47230 }
@media (prefers-color-scheme: dark) {
  text { fill: #9c9c9c }
  .title, .value { fill: #efefef }
  .bg { fill: #191919 }
  .axis { stroke: #474747 }
  .plexdb { fill: #338ced }
  .cassandra { fill: #e76624 }
}
"""

WIDTH, PANEL, LEFT, BAR = 760, 370, 60, 18
TOP = 68


def bar(x, y, w, cls):
    r = min(4, w)
    return (f'<path class="{cls}" d="M{x},{y}h{w - r:.1f}q{r},0 {r},{r}v{BAR - 2 * r}'
            f'q0,{r} -{r},{r}h-{w - r:.1f}z"/>')


def svg(targets):
    shown = [t for t in NAMES if t in targets]
    group = len(shown) * (BAR + 2) + 18
    height = TOP + len(WORKLOADS) * group
    out = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {WIDTH} {height}" width="{WIDTH}" '
           f'height="{height}" role="img" aria-label="cassandra-stress throughput and p99 latency">',
           f"<style>{STYLE}</style>", f'<rect class="bg" width="{WIDTH}" height="{height}" rx="6"/>']
    for i, target in enumerate(shown):
        x = 16 + i * 90
        out += [f'<rect class="{target}" x="{x}" y="14" width="10" height="10" rx="2"/>',
                f'<text x="{x + 16}" y="24">{NAMES[target]}</text>']
    for p, (title, metric, fmt) in enumerate(PANELS):
        x0 = 16 + p * PANEL + LEFT - 16
        top = max(targets[t][w][metric] for t in shown for w in WORKLOADS)
        scale = (PANEL - LEFT - 70) / top
        out.append(f'<text class="title" x="{16 + p * PANEL}" y="52">{title}</text>')
        for g, workload in enumerate(WORKLOADS):
            y = TOP + g * group
            out.append(f'<text x="{16 + p * PANEL}" y="{y + (group - 18) / 2 + 4}">{workload.capitalize()}</text>')
            for i, target in enumerate(shown):
                value = targets[target][workload][metric]
                yb, w = y + i * (BAR + 2), value * scale
                out += [bar(x0, yb, w, target),
                        f'<text class="value" x="{x0 + w + 6:.1f}" y="{yb + 13.5}">{fmt.format(value)}</text>']
        out.append(f'<line class="axis" x1="{x0}" x2="{x0}" y1="{TOP - 4}" y2="{height - 14}"/>')
    return "\n".join(out + ["</svg>"]) + "\n"


def main(baseline, out):
    b = json.load(open(baseline))
    s, out = b["setup"], pathlib.Path(out)
    (out / "benchmark.svg").write_text(svg(b["targets"]))
    alt = "; ".join(f"{NAMES[t]} {w} {b['targets'][t][w]['ops_per_sec']:,.0f} ops/s, p99 {b['targets'][t][w]['p99']:.2f} ms"
                    for t in NAMES if t in b["targets"] for w in WORKLOADS)
    with open(out / "README.md", "a") as f:
        f.write(f"""
## Performance

![{alt}](benchmark.svg)

`cassandra-stress` against PlexDB `{s['commit'][:7]}` and `{s['cassandra_image']}`, {b['generated'][:10]}. \
{s['ops']:,} operations, {s['threads']} client threads, median of {s['reps'] - 1} runs. \
{s['cpu']}, {s['disk']} ({s['filesystem']}), server and client sharing CPUs {s['cpus']}. \
PlexDB syncs every write to disk before answering; Cassandra's default syncs every 10 seconds. \
[Method](https://github.com/patricklbell/plexdb/blob/master/tools/bench/README.md).
""")


if __name__ == "__main__":
    main(*sys.argv[1:])
