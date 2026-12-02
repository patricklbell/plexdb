"""Break down the durable write path from a Tracy unwrap export (tracy-csvexport -u).

usage: commit_report.py <events.csv>
"""
import csv, sys, bisect, statistics as st, collections

ev = collections.defaultdict(list)
for e in csv.DictReader(open(sys.argv[1]), delimiter='|'):
    t0 = int(e['ns_since_start']); dt = int(e['exec_time_ns'])
    ev[e['name']].append((t0, dt, e['thread'], e['value']))
for v in ev.values():
    v.sort()


def pct(xs, p):
    xs = sorted(xs); return xs[min(len(xs) - 1, int(p / 100 * len(xs)))]


def dist(name, xs, unit=1e3, u='us'):
    if not xs:
        return
    print(f"  {name:34s} n={len(xs):6d} mean={st.mean(xs)/unit:8.1f} p50={pct(xs,50)/unit:8.1f} "
          f"p90={pct(xs,90)/unit:8.1f} p99={pct(xs,99)/unit:8.1f} max={max(xs)/unit:9.1f} {u}")


req = [e for e in ev['engine::execute(prepared)']]
t_first, t_last = req[0][0], req[-1][0] + req[-1][1]
wall = (t_last - t_first) / 1e9
print(f"window {wall:.2f} s, {len(req)} prepared executes, {len(req)/wall:.0f}/s")

print("\nrequest path (per prepared execute):")
dist('engine::execute(prepared)', [e[1] for e in req])
for n in ['engine::update', 'parsers::parse', 'btree::insert', 'pager::new_page', 'send_frame']:
    dist(n, [e[1] for e in ev[n]])

print("\nflush loop (one wal::commit per batch):")
commits = ev['wal::commit (write,fsync)']
dist('wal::commit (write,fsync)', [e[1] for e in commits])
pages = [int(e[3].split()[0]) for e in commits if e[3]]
if pages:
    c = collections.Counter(pages)
    print(f"  pages per batch: mean {st.mean(pages):.2f}  " + ", ".join(f"{k}:{c[k]}" for k in sorted(c)[:12]))
print(f"  batches per prepared execute: {len(commits)/len(req):.3f}")
dist('uring::fsync', [e[1] for e in ev['uring::fsync']])
dist('uring::file_write', [e[1] for e in ev['uring::file_write']])
dist('uring::file_buf_wait', [e[1] for e in ev['uring::file_buf_wait']])

# file_write split by whether an fsync was in flight when it started
fs = ev['uring::fsync']
fs_start = [x[0] for x in fs]
during, idle = [], []
for t0, dt, *_ in ev['uring::file_write']:
    i = bisect.bisect_right(fs_start, t0) - 1
    (during if i >= 0 and fs[i][0] + fs[i][1] > t0 else idle).append(dt)
dist('file_write, fsync in flight', during)
dist('file_write, no fsync in flight', idle)

# gap between consecutive commits: the flush loop is idle when this exceeds 0
gaps = [b[0] - (a[0] + a[1]) for a, b in zip(commits, commits[1:])]
busy = sum(e[1] for e in commits) / (t_last - t_first)
print(f"  flush loop busy {busy*100:.1f}% of window; idle gap between commits p50={pct(gaps,50)/1e3:.1f}us p90={pct(gaps,90)/1e3:.1f}us")

print("\ncheckpoints:")
cps = ev['pager::checkpoint']
dist('pager::checkpoint', [e[1] for e in cps], 1e6, 'ms')
print(f"  share of flush-loop time: {sum(e[1] for e in cps) / max(1, sum(e[1] for e in commits) + sum(e[1] for e in cps)) * 100:.1f}%")
# requests that overlapped a checkpoint
cp_iv = [(e[0], e[0] + e[1]) for e in cps]
hit = [e[1] for e in req if any(a < e[0] + e[1] and e[0] < b for a, b in cp_iv)]
dist('requests overlapping a checkpoint', hit)
