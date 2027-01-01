import mmap
import os
import statistics as st
import subprocess
import time

SIZE = 64 << 20
O_DIRECT = getattr(os, "O_DIRECT", 0)


def stats(dev):
    for l in open("/proc/diskstats"):
        f = l.split()
        if f[2] == dev:
            return int(f[7]), int(f[9]), int(f[18])  # writes, sectors written, flushes


def prepare(path, nocow):
    if os.path.exists(path):
        os.unlink(path)
    open(path, "wb").close()
    if nocow:
        subprocess.run(["chattr", "+C", path], check=True)
    with open(path, "r+b") as f:
        z = b"\0" * (1 << 20)
        for _ in range(SIZE >> 20):
            f.write(z)
        f.flush(); os.fsync(f.fileno())


def run(args, name, nocow, flags, sync, same_offset=False):
    path = os.path.join(args.directory, "probe.wal")
    prepare(path, nocow)
    fd = os.open(path, os.O_RDWR | flags)
    buf = mmap.mmap(-1, args.kib << 10)
    buf.write(b"\xab" * (args.kib << 10))
    lat = []
    w0 = stats(args.device)
    for i in range(args.iterations):
        off = 0 if same_offset else (i * (args.kib << 10)) % SIZE
        t = time.perf_counter()
        os.pwritev(fd, [buf], off)
        if sync:
            os.fdatasync(fd)
        lat.append(time.perf_counter() - t)
    w1 = stats(args.device)
    os.close(fd)
    os.unlink(path)
    n = args.iterations
    print(f"{name:44s} p50 {st.median(lat)*1e3:5.2f} ms  writes/commit {(w1[0]-w0[0])/n:5.2f}  "
          f"KiB/commit {(w1[1]-w0[1])*512/1024/n:6.1f}  flushes/commit {(w1[2]-w0[2])/n:4.2f}")


def probe(args):
    run(args, "CoW file, buffered + fdatasync", False, 0, True)
    run(args, "nodatacow, buffered + fdatasync", True, 0, True)
    run(args, "nodatacow, buffered + fdatasync, same offset", True, 0, True, True)
    run(args, "nodatacow, O_DIRECT + fdatasync", True, O_DIRECT, True)
    run(args, "nodatacow, O_DIRECT|O_DSYNC (no fdatasync)", True, O_DIRECT | os.O_DSYNC, False)
