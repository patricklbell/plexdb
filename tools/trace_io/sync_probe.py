"""What the block device does for one WAL-style commit (write N KiB + sync) under different
file setups, measured from /proc/diskstats. Not a database benchmark: one writer, no plexdb.

usage: sync_probe.py <dir on the device> <dev> [iterations] [kib per commit]
"""
import mmap, os, statistics as st, subprocess, sys, time

d, dev = sys.argv[1], sys.argv[2]
iters = int(sys.argv[3]) if len(sys.argv) > 3 else 1000
kib = int(sys.argv[4]) if len(sys.argv) > 4 else 24
size = 64 << 20


def stats():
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
        for _ in range(size >> 20):
            f.write(z)
        f.flush(); os.fsync(f.fileno())


def run(name, nocow, flags, sync, same_offset=False):
    path = os.path.join(d, "probe.wal")
    prepare(path, nocow)
    fd = os.open(path, os.O_RDWR | flags)
    buf = mmap.mmap(-1, kib << 10)
    buf.write(b"\xab" * (kib << 10))
    lat = []
    w0 = stats()
    for i in range(iters):
        off = 0 if same_offset else (i * (kib << 10)) % size
        t = time.perf_counter()
        os.pwritev(fd, [buf], off)
        if sync:
            os.fdatasync(fd)
        lat.append(time.perf_counter() - t)
    w1 = stats()
    os.close(fd)
    os.unlink(path)
    n = iters
    print(f"{name:44s} p50 {st.median(lat)*1e3:5.2f} ms  writes/commit {(w1[0]-w0[0])/n:5.2f}  "
          f"KiB/commit {(w1[1]-w0[1])*512/1024/n:6.1f}  flushes/commit {(w1[2]-w0[2])/n:4.2f}")


O_DIRECT = getattr(os, "O_DIRECT", 0)
run("CoW file, buffered + fdatasync", False, 0, True)
run("nodatacow, buffered + fdatasync", True, 0, True)
run("nodatacow, buffered + fdatasync, same offset", True, 0, True, True)
run("nodatacow, O_DIRECT + fdatasync", True, O_DIRECT, True)
run("nodatacow, O_DIRECT|O_DSYNC (no fdatasync)", True, O_DIRECT | os.O_DSYNC, False)
