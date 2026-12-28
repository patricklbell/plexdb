"""Say what the event loop thread spent its time on, and whether file I/O is the bottleneck.

usage: bottleneck.py <events.csv>     (tracy-csvexport -u -s '|')

Splits the time in which requests were active into:
  cpu         the thread is running
  disk wait   the thread sleeps, or blocks under --sync-io, while a file operation is in flight
  idle        the thread sleeps with no file operation in flight: it is waiting for clients
"""
import collections, csv, sys

IO = ("io::file_read", "io::file_write", "io::file_sync")
ev = collections.defaultdict(list)
for e in csv.DictReader(open(sys.argv[1]), delimiter="|"):
    t = int(e["ns_since_start"])
    ev[e["name"]].append((t, t + int(e["exec_time_ns"])))


def union(spans):
    out = []
    for a, b in sorted(spans):
        if out and a <= out[-1][1]:
            out[-1][1] = max(out[-1][1], b)
        else:
            out.append([a, b])
    return out


def intersect(xs, ys):
    out, i, j = [], 0, 0
    while i < len(xs) and j < len(ys):
        a, b = max(xs[i][0], ys[j][0]), min(xs[i][1], ys[j][1])
        if a < b:
            out.append([a, b])
        if xs[i][1] < ys[j][1]:
            i += 1
        else:
            j += 1
    return out


def total(xs):
    return sum(b - a for a, b in xs)


requests = ev["engine::execute"]
if not requests:
    sys.exit("no requests in the trace")
# the load, without the pauses in which the client sets up or warms up
PAUSE_NS = 20_000_000
load = [[a, b - PAUSE_NS] for a, b in union([(a, b + PAUSE_NS) for a, b in requests])]

wall = total(load)
asleep = intersect(union(ev["loop::epoll_wait"]), load)
io = intersect(union([s for name in IO for s in ev[name]]), load)
# an asynchronous backend submits when the loop blocks; a synchronous one never does
blocking = not ev["loop::file_submit"]
stopped = union(asleep + io) if blocking else asleep
disk = total(intersect(stopped, io))
cpu = wall - total(stopped)
idle = total(stopped) - disk

print(f"load {wall / 1e9:.2f} s, {len(requests)} requests, {len(requests) / wall * 1e9:.0f}/s, "
      f"{'synchronous' if blocking else 'asynchronous'} file I/O")
for name, t in (("cpu", cpu), ("disk wait", disk), ("idle", idle)):
    print(f"  {name:10s} {t / wall * 100:5.1f}%  {t / len(requests) / 1e3:8.2f} us/request")
print(f"  file operations in flight {total(io) / wall * 100:.1f}% of the time")
for name in IO:
    spans = [x for x in ev[name] if any(a <= x[0] < b for a, b in load)]
    if spans:
        d = sorted(b - a for a, b in spans)
        print(f"    {name:16s} n={len(d):7d}  per request {len(d) / len(requests):7.4f}  "
              f"p50 {d[len(d) // 2] / 1e3:8.1f} us  p99 {d[len(d) * 99 // 100] / 1e3:8.1f} us")

top = max((cpu, "CPU"), (disk, "FILE I/O"), (idle, "THE CLIENTS"))
print(f"bottleneck: {top[1]}")
if top[1] != "FILE I/O":
    print("  ** file I/O is not the bottleneck of this run **")
