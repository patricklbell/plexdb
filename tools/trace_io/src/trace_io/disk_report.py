import collections
import csv


def report(args):
    rows = [{k: int(v) for k, v in r.items()} for r in csv.DictReader(open(args.disk))]
    tx = args.transactions

    # busy window: first..last sample whose flush counter advanced
    adv = [i for i in range(1, len(rows)) if rows[i]['flush_ios'] > rows[i - 1]['flush_ios']]
    if not adv:
        raise SystemExit("the device never flushed while sampled")
    a, b = rows[adv[0] - 1], rows[adv[-1]]
    win = rows[adv[0] - 1:adv[-1] + 1]
    dt = (b['t_ns'] - a['t_ns']) / 1e9
    d = {k: b[k] - a[k] for k in a}
    print(f"busy window {dt:.2f} s, {len(win)} samples (mean period {dt / len(win) * 1e6:.0f} us)")
    print(f"  writes   {d['wr_ios']:8d}  {d['wr_ios'] / dt:8.0f}/s  merged {d['wr_merges']}  "
          f"{d['wr_sec'] * 512 / 2**20:8.1f} MiB  {d['wr_sec'] * 512 / max(d['wr_ios'], 1) / 1024:6.1f} KiB/io  "
          f"device time {d['wr_ms'] / max(d['wr_ios'], 1) * 1000:6.0f} us/io")
    print(f"  flushes  {d['flush_ios']:8d}  {d['flush_ios'] / dt:8.0f}/s  device time {d['flush_ms'] / max(d['flush_ios'], 1) * 1000:6.0f} us/flush")
    print(f"  reads    {d['rd_ios']:8d}  {d['rd_sec'] * 512 / 2**20:8.1f} MiB")
    print(f"  util (io_ms/elapsed) {d['io_ms'] / 1e3 / dt * 100:5.1f}%   mean queue depth (weighted_ms/elapsed) {d['weighted_ms'] / 1e3 / dt:5.2f}")
    if tx:
        print(f"  per transaction: {d['wr_ios'] / tx:5.2f} writes, {d['flush_ios'] / tx:5.2f} flushes, "
              f"{d['wr_sec'] * 512 / tx / 1024:6.1f} KiB written")
    hist = collections.Counter(r['inflight_wr'] + r['inflight_rd'] for r in win)
    n = sum(hist.values())
    print("  in-flight requests seen by the block layer (fraction of samples):")
    for k in sorted(hist):
        print(f"    {k:3d}: {hist[k] / n * 100:5.1f}%")
