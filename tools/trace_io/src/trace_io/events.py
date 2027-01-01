import collections
import csv
import statistics
import sys
from typing import NamedTuple


class Event(NamedTuple):
    start: int
    end: int
    thread: str
    value: str

    @property
    def duration(self):
        return self.end - self.start


def read_events(path):
    """Zone name -> its events by start time, in nanoseconds."""
    events = collections.defaultdict(list)
    with open(path, newline="") as f:
        reader = csv.DictReader(f, delimiter="|")
        if "ns_since_start" not in (reader.fieldnames or []):
            sys.exit(f"{path} is not an export of every event: pass tracy-csvexport -u -s '|'")
        for e in reader:
            start = int(e["ns_since_start"])
            events[e["name"]].append(Event(start, start + int(e["exec_time_ns"]), e["thread"], e["value"]))
    for spans in events.values():
        spans.sort()
    return events


def read_requests(events):
    requests = events["engine::execute"]
    if not requests:
        sys.exit("no requests in the trace")
    return requests


def percentile(xs, p):
    xs = sorted(xs)
    return xs[min(len(xs) - 1, len(xs) * p // 100)]


def print_distribution(name, xs, unit=1e3, suffix="us"):
    if xs:
        print(f"  {name:30s} n={len(xs):7d} sum={sum(xs) / 1e6:9.1f} ms  mean={statistics.mean(xs) / unit:8.1f} "
              f"p50={percentile(xs, 50) / unit:8.1f} p99={percentile(xs, 99) / unit:8.1f} max={max(xs) / unit:9.1f} {suffix}")
