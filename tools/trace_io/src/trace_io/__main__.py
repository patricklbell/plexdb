import argparse
import bisect
import collections
import csv
import re
import sys

from trace_io.intervals import combinations, total, union


def read_events(path):
    """Zone name -> (start, end) of its events, in nanoseconds."""
    events = collections.defaultdict(list)
    with open(path, newline="") as f:
        reader = csv.DictReader(f, delimiter="|")
        if "ns_since_start" not in (reader.fieldnames or []):
            sys.exit(f"{path} does not list events: export it with tracy-csvexport -u -s '|'")
        for e in reader:
            start = int(e["ns_since_start"])
            events[e["name"]].append((start, start + int(e["exec_time_ns"])))
    return events


def matching(events, pattern):
    spans = [s for name in events if re.search(pattern, name) for s in events[name]]
    if not spans:
        sys.exit(f"no zone matches '{pattern}'")
    return spans


def clip(spans, start, end):
    return [[max(a, start), min(b, end)] for a, b in spans if a < end and b > start]


def window_of(events, args):
    spans = [s for zone in events.values() for s in zone]
    if not spans:
        sys.exit("the trace has no events")
    first, last = min(a for a, _ in spans), max(b for _, b in spans)
    start = first if args.start is None else first + int(args.start * 1e9)
    end = last if args.end is None else first + int(args.end * 1e9)
    window = clip(union(matching(events, args.during)) if args.during else [[first, last]], start, end)
    if not window:
        sys.exit("nothing in that window")
    print(f"window {total(window) / 1e9:.3f} s, from {(window[0][0] - first) / 1e9:.3f} to {(window[-1][1] - first) / 1e9:.3f} s")
    return window


def zones(events, args):
    window = window_of(events, args)
    starts = [a for a, _ in window]

    def inside(t):
        i = bisect.bisect_right(starts, t) - 1
        return i >= 0 and t < window[i][1]

    rows = []
    for name, spans in events.items():
        durations = sorted(b - a for a, b in spans if inside(a)) if re.search(args.pattern, name) else []
        if durations:
            active = sum(t for key, t in combinations(window, [union(spans)]).items() if key)
            rows.append((sum(durations), name, durations, active))
    print(f"{'zone':36s} {'count':>8s} {'sum ms':>10s} {'active':>7s} {'mean us':>9s} {'p50':>9s} {'p99':>9s} {'max':>9s}")
    for time, name, d, active in sorted(rows, reverse=True):
        at = lambda p: d[min(len(d) - 1, len(d) * p // 100)] / 1e3
        print(f"{name[:36]:36s} {len(d):8d} {time / 1e6:10.1f} {active / total(window):7.1%} {time / len(d) / 1e3:9.1f} "
              f"{at(50):9.1f} {at(99):9.1f} {d[-1] / 1e3:9.1f}")


def overlap(events, args):
    window = window_of(events, args)
    times = combinations(window, [union(matching(events, p)) for p in args.patterns])
    for key, time in sorted(times.items(), key=lambda kv: -kv[1]):
        print(f"{time / total(window):7.1%} {time / 1e6:10.1f} ms  {' + '.join(args.patterns[i] for i in sorted(key)) or '(none)'}")


def main():
    options = argparse.ArgumentParser(add_help=False)
    options.add_argument("events", metavar="events.csv")
    options.add_argument("--during", metavar="PATTERN", help="only while a matching zone is active")
    options.add_argument("--start", type=float, metavar="S", help="seconds into the trace")
    options.add_argument("--end", type=float, metavar="S")

    parser = argparse.ArgumentParser(prog="trace-io", epilog="patterns are regular expressions, matched anywhere in a zone's name")
    commands = parser.add_subparsers(required=True, metavar="command")
    p = commands.add_parser("zones", parents=[options], help="count and durations of each zone")
    p.add_argument("pattern", nargs="?", default="")
    p.set_defaults(run=zones)
    p = commands.add_parser("overlap", parents=[options], help="how long zones are active alone, together and not at all")
    p.add_argument("patterns", nargs="+", metavar="pattern")
    p.set_defaults(run=overlap)

    args = parser.parse_args()
    args.run(read_events(args.events), args)


if __name__ == "__main__":
    main()
