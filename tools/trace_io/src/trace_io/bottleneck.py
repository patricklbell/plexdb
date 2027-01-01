from trace_io.events import read_events, read_requests

IO = ("io::file_read", "io::file_write", "io::file_sync")
PAUSE_NS = 20_000_000


def spans_of(events, name):
    return [(e.start, e.end) for e in events[name]]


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


def report(args):
    events = read_events(args.events)
    requests = read_requests(events)
    # the load, without the pauses in which the client sets up or warms up
    load = [[a, b - PAUSE_NS] for a, b in union([(a, b + PAUSE_NS) for a, b, *_ in requests])]

    wall = total(load)
    asleep = intersect(union(spans_of(events, "loop::epoll_wait")), load)
    io = intersect(union([s for name in IO for s in spans_of(events, name)]), load)
    # an asynchronous backend submits when the loop blocks; a synchronous one never does
    blocking = not events["loop::file_submit"]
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
        spans = [x for x in spans_of(events, name) if any(a <= x[0] < b for a, b in load)]
        if spans:
            d = sorted(b - a for a, b in spans)
            print(f"    {name:16s} n={len(d):7d}  per request {len(d) / len(requests):7.4f}  "
                  f"p50 {d[len(d) // 2] / 1e3:8.1f} us  p99 {d[len(d) * 99 // 100] / 1e3:8.1f} us")

    top = max((cpu, "CPU"), (disk, "FILE I/O"), (idle, "THE CLIENTS"))
    print(f"bottleneck: {top[1]}")
    if top[1] != "FILE I/O":
        print("  ** file I/O is not the bottleneck of this run **")
