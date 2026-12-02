"""Sample a block device's /proc/diskstats and /sys/block/<dev>/inflight at a fixed period until
SIGINT/SIGTERM, writing one CSV row per sample. Unprivileged view of what the device is doing.

usage: disk_sample.py <dev> <out.csv> [period_us]
columns: t_ns (CLOCK_MONOTONIC), rd_ios, rd_sec, rd_ms, wr_ios, wr_merges, wr_sec, wr_ms, in_flight,
         io_ms, weighted_ms, flush_ios, flush_ms, inflight_rd, inflight_wr
"""
import os, signal, sys, time

dev, out = sys.argv[1], sys.argv[2]
period = (int(sys.argv[3]) if len(sys.argv) > 3 else 500) / 1e6
stop = False


def on_signal(*_):
    global stop
    stop = True


signal.signal(signal.SIGINT, on_signal)
signal.signal(signal.SIGTERM, on_signal)

ds = open("/proc/diskstats", "rb", buffering=0)
inf = open(f"/sys/block/{dev}/inflight", "rb", buffering=0)
key = f" {dev} ".encode()
rows = []
while not stop:
    t = time.clock_gettime_ns(time.CLOCK_MONOTONIC)
    ds.seek(0); text = ds.read(1 << 16)
    inf.seek(0); fl = inf.read().split()
    line = next(l for l in text.split(b"\n") if key in l)
    f = line.split()[3:]
    # f: rd_ios rd_merges rd_sec rd_ms wr_ios wr_merges wr_sec wr_ms in_flight io_ms weighted_ms
    #    disc_ios disc_merges disc_sec disc_ms flush_ios flush_ms
    rows.append((t, f[0], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[15], f[16], fl[0], fl[1]))
    time.sleep(period)

with open(out, "w") as o:
    o.write("t_ns,rd_ios,rd_sec,rd_ms,wr_ios,wr_merges,wr_sec,wr_ms,in_flight,io_ms,weighted_ms,flush_ios,flush_ms,inflight_rd,inflight_wr\n")
    for r in rows:
        o.write(",".join(x if isinstance(x, str) else (x.decode() if isinstance(x, bytes) else str(x)) for x in r) + "\n")
