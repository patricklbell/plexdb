import bisect
import collections
import statistics

from trace_io.events import percentile, print_distribution, read_events, read_requests


def durations(events):
    return [e.duration for e in events]


def report(args):
    events = read_events(args.events)
    requests = read_requests(events)
    commits = events["wal::commit (write,fsync)"]
    checkpoints = events["pager::checkpoint"]
    if not commits:
        raise SystemExit("no commits in the trace")
    window = max(r.end for r in requests) - requests[0].start
    print(f"window {window / 1e9:.2f} s, {len(requests)} requests, {len(requests) / window * 1e9:.0f}/s")

    print("\nrequests:")
    for name in ("engine::execute", "engine::apply_write", "parsers::parse", "btree::insert", "pager::tx_lock_wait",
                 "pager::commit_wait", "send_frame"):
        print_distribution(name, durations(events[name]))

    print("\nflushes, one commit to the WAL each:")
    print_distribution("wal::commit", durations(commits))
    pages = collections.Counter(int(c.value.split()[0]) for c in commits if c.value)
    if pages:
        print(f"  pages per flush: mean {statistics.mean(pages.elements()):.2f}  "
              + ", ".join(f"{k}:{pages[k]}" for k in sorted(pages)[:12]))
    print(f"  flushes per request: {len(commits) / len(requests):.3f}")
    for name in ("pager::batch_wait", "io::file_sync", "io::file_write", "uring::file_buf_wait"):
        print_distribution(name, durations(events[name]))

    syncs = events["io::file_sync"]
    starts = [s.start for s in syncs]
    during, outside = [], []
    for write in events["io::file_write"]:
        i = bisect.bisect_right(starts, write.start) - 1
        (during if i >= 0 and syncs[i].end > write.start else outside).append(write.duration)
    print_distribution("write, sync in flight", during)
    print_distribution("write, no sync in flight", outside)

    gaps = [b.start - a.end for a, b in zip(commits, commits[1:])]
    print(f"  flushing {sum(durations(commits)) / window * 100:.1f}% of the time", end="")
    print(f", gap between flushes p50 {percentile(gaps, 50) / 1e3:.1f} us p90 {percentile(gaps, 90) / 1e3:.1f} us" if gaps else "")

    print("\ncheckpoints:")
    print_distribution("pager::checkpoint", durations(checkpoints), 1e6, "ms")
    print_distribution("requests overlapping one",
                       [r.duration for r in requests if any(c.start < r.end and r.start < c.end for c in checkpoints)])
