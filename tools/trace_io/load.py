"""Drive plexdb with distinct phases so the Tracy capture shows each IO pattern.

phases (separated by ~300 ms idle gaps, each tagged with a marker query):
  1 seq_insert     one connection, sequential prepared INSERTs
  2 seq_select     one connection, sequential prepared point SELECTs
  3 pipelined      one connection, 32 requests in flight (execute_async)
  4 multi_conn     8 connections (separate clusters), each sequential, mixed
  5 big_scan       one full-table SELECT while 4 connections issue point writes
"""
import sys, time, threading
from cassandra.cluster import Cluster
from cassandra.policies import WhiteListRoundRobinPolicy

PORT = int(sys.argv[1])
N = int(sys.argv[2]) if len(sys.argv) > 2 else 200


def connect():
    c = Cluster(["127.0.0.1"], port=PORT, protocol_version=4,
                load_balancing_policy=WhiteListRoundRobinPolicy(["127.0.0.1"]),
                control_connection_timeout=10, connect_timeout=10)
    return c, c.connect()


def mark(s, name):
    # a cheap, recognisable query: shows up as its own handle_envelope in the trace
    s.execute(f"SELECT * FROM io.kv WHERE k = {-abs(hash(name)) % 1000 - 1}")
    time.sleep(0.3)


def timed(label, fn):
    t = time.perf_counter(); n = fn(); dt = time.perf_counter() - t
    print(f"{label:14s} {n:6d} req  {dt*1e3:8.1f} ms  {n/dt:9.0f} req/s  {dt/n*1e6:8.1f} us/req")


cluster, s = connect()
s.execute("CREATE KEYSPACE IF NOT EXISTS io WITH replication = {'class':'SimpleStrategy','replication_factor':1}")
s.execute("CREATE TABLE IF NOT EXISTS io.kv (k int PRIMARY KEY, v text)")
ins = s.prepare("INSERT INTO io.kv (k, v) VALUES (?, ?)")
sel = s.prepare("SELECT v FROM io.kv WHERE k = ?")
time.sleep(0.3)

mark(s, "phase1")
timed("seq_insert", lambda: [s.execute(ins, (i, "x" * 64)) for i in range(N)] and N)

mark(s, "phase2")
timed("seq_select", lambda: [s.execute(sel, (i,)) for i in range(N)] and N)

mark(s, "phase3")
def pipelined():
    futs = []
    for i in range(N):
        futs.append(s.execute_async(ins, (N + i, "y" * 64)))
        if len(futs) >= 32:
            futs.pop(0).result()
    for f in futs: f.result()
    return N
timed("pipelined32", pipelined)

mark(s, "phase4")
def multi(conns=8):
    sessions = [connect() for _ in range(conns)]
    preps = [(ss.prepare("INSERT INTO io.kv (k, v) VALUES (?, ?)"), ss.prepare("SELECT v FROM io.kv WHERE k = ?")) for _, ss in sessions]
    per = N // conns
    def worker(j):
        ss = sessions[j][1]; pi, ps = preps[j]
        for i in range(per):
            k = 10_000 + j * per + i
            ss.execute(pi, (k, "z" * 64)) if i % 2 == 0 else ss.execute(ps, (k - 1,))
    ts = [threading.Thread(target=worker, args=(j,)) for j in range(conns)]
    t = time.perf_counter(); [x.start() for x in ts]; [x.join() for x in ts]; dt = time.perf_counter() - t
    print(f"{'multi_conn8':14s} {per*conns:6d} req  {dt*1e3:8.1f} ms  {per*conns/dt:9.0f} req/s")
    for c, _ in sessions: c.shutdown()
    return per * conns
multi()

mark(s, "phase5")
def scan_vs_writes():
    sessions = [connect() for _ in range(4)]
    stop = threading.Event(); lat = []
    def writer(j):
        ss = sessions[j][1]; p = ss.prepare("INSERT INTO io.kv (k, v) VALUES (?, ?)"); i = 0
        while not stop.is_set():
            t = time.perf_counter(); ss.execute(p, (50_000 + j * 100_000 + i, "w")); lat.append(time.perf_counter() - t); i += 1
    ts = [threading.Thread(target=writer, args=(j,)) for j in range(4)]
    [x.start() for x in ts]; time.sleep(0.2)
    t = time.perf_counter(); rows = list(s.execute("SELECT * FROM io.kv")); dt = time.perf_counter() - t
    time.sleep(0.2); stop.set(); [x.join() for x in ts]
    lat.sort()
    print(f"big_scan       {len(rows)} rows in {dt*1e3:.1f} ms; concurrent writes n={len(lat)} p50={lat[len(lat)//2]*1e3:.2f} ms max={lat[-1]*1e3:.2f} ms")
    for c, _ in sessions: c.shutdown()
scan_vs_writes()
mark(s, "end")
cluster.shutdown()
