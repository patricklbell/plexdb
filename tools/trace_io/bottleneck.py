"""Say what the event loop thread spent its time on, and whether file I/O is the bottleneck.

usage: bottleneck.py <events.csv>     (tracy-csvexport -u -s '|')

Splits the window between the first and last request into:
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


def overlap(xs, ys):
    i = j = total = 0
    while i < len(xs) and j < len(ys):
        total += max(0, min(xs[i][1], ys[j][1]) - max(xs[i][0], ys[j][0]))
        if xs[i][1] < ys[j][1]:
            i += 1
        else:
            j += 1
    return total


def total(xs):
    return sum(b - a for a, b in xs)


requests = ev["engine::execute"]
if not requests:
    sys.exit("no requests in the trace")
first, last = min(a for a, _ in requests), max(b for _, b in requests)
clip = lambda spans: [(max(a, first), min(b, last)) for a, b in spans if b > first and a < last]

wall = last - first
asleep = union(clip(ev["loop::epoll_wait"]))
io = union(clip([s for name in IO for s in ev[name]]))
# an asynchronous backend submits when the loop blocks; a synchronous one never does
blocking = not ev["loop::file_submit"]
stopped = union(asleep + io) if blocking else asleep
disk = overlap(stopped, io)
cpu = wall - total(stopped)
idle = total(stopped) - disk

print(f"window {wall / 1e9:.2f} s, {len(requests)} requests, {len(requests) / wall * 1e9:.0f}/s, "
      f"{'synchronous' if blocking else 'asynchronous'} file I/O")
for name, t in (("cpu", cpu), ("disk wait", disk), ("idle", idle)):
    print(f"  {name:10s} {t / wall * 100:5.1f}%  {t / len(requests) / 1e3:8.2f} us/request")
print(f"  file operations in flight {total(io) / wall * 100:.1f}% of the window")
for name in IO:
    spans = clip(ev[name])
    if spans:
        d = sorted(b - a for a, b in spans)
        print(f"    {name:16s} n={len(d):7d}  per request {len(d) / len(requests):7.4f}  "
              f"p50 {d[len(d) // 2] / 1e3:8.1f} us  p99 {d[len(d) * 99 // 100] / 1e3:8.1f} us")

top = max((cpu, "CPU"), (disk, "FILE I/O"), (idle, "THE CLIENTS"))
print(f"bottleneck: {top[1]}")
if top[1] != "FILE I/O":
    print("  ** file I/O is not the bottleneck of this run **")
