import signal
import time

# @note fields of a /proc/diskstats line after the device name
DISKSTATS = {"rd_ios": 0, "rd_sec": 2, "rd_ms": 3, "wr_ios": 4, "wr_merges": 5, "wr_sec": 6, "wr_ms": 7, "in_flight": 8,
             "io_ms": 9, "weighted_ms": 10, "flush_ios": 15, "flush_ms": 16}


def sample(args):
    stopped = []
    for s in (signal.SIGINT, signal.SIGTERM):
        signal.signal(s, lambda *_: stopped.append(True))

    key = f" {args.device} ".encode()
    rows = []
    with open("/proc/diskstats", "rb", buffering=0) as stats, \
         open(f"/sys/block/{args.device}/inflight", "rb", buffering=0) as inflight:
        while not stopped:
            t = time.clock_gettime_ns(time.CLOCK_MONOTONIC)
            stats.seek(0)
            text = stats.read(1 << 16)
            inflight.seek(0)
            fields = next(l for l in text.split(b"\n") if key in l).split()[3:]
            rows.append([str(t)] + [fields[i].decode() for i in DISKSTATS.values()] + inflight.read().decode().split())
            time.sleep(args.period_us / 1e6)

    with open(args.out, "w") as out:
        for row in [["t_ns", *DISKSTATS, "inflight_rd", "inflight_wr"], *rows]:
            out.write(",".join(row) + "\n")
