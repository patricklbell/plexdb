import threading
import time


def connect(port):
    from cassandra.cluster import Cluster
    from cassandra.policies import WhiteListRoundRobinPolicy

    c = Cluster(["127.0.0.1"], port=port, protocol_version=4,
                load_balancing_policy=WhiteListRoundRobinPolicy(["127.0.0.1"]),
                control_connection_timeout=10, connect_timeout=10)
    return c, c.connect()


def mark(s, name):
    # the pause splits the phases in a trace
    s.execute(f"SELECT * FROM io.kv WHERE k = {-abs(hash(name)) % 1000 - 1}")
    time.sleep(0.3)


def timed(label, fn):
    t = time.perf_counter(); n = fn(); dt = time.perf_counter() - t
    print(f"{label:14s} {n:6d} req  {dt*1e3:8.1f} ms  {n/dt:9.0f} req/s  {dt/n*1e6:8.1f} us/req")


def drive(args):
    cluster, s = connect(args.port)
    s.execute("CREATE KEYSPACE IF NOT EXISTS io WITH replication = {'class':'SimpleStrategy','replication_factor':1}")
    s.execute("CREATE TABLE IF NOT EXISTS io.kv (k int PRIMARY KEY, v text)")
    ins = s.prepare("INSERT INTO io.kv (k, v) VALUES (?, ?)")
    sel = s.prepare("SELECT v FROM io.kv WHERE k = ?")
    time.sleep(0.3)
    n_requests = args.requests

    mark(s, "phase1")
    timed("seq_insert", lambda: [s.execute(ins, (i, "x" * 64)) for i in range(n_requests)] and n_requests)

    mark(s, "phase2")
    timed("seq_select", lambda: [s.execute(sel, (i,)) for i in range(n_requests)] and n_requests)

    mark(s, "phase3")
    def pipelined():
        futs = []
        for i in range(n_requests):
            futs.append(s.execute_async(ins, (n_requests + i, "y" * 64)))
            if len(futs) >= 32:
                futs.pop(0).result()
        for f in futs: f.result()
        return n_requests
    timed("pipelined32", pipelined)

    mark(s, "phase4")
    def multi(conns=8):
        sessions = [connect(args.port) for _ in range(conns)]
        preps = [(ss.prepare("INSERT INTO io.kv (k, v) VALUES (?, ?)"), ss.prepare("SELECT v FROM io.kv WHERE k = ?")) for _, ss in sessions]
        per = n_requests // conns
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
        sessions = [connect(args.port) for _ in range(4)]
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
