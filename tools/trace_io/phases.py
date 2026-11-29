"""Split a Tracy unwrap export into load phases (idle gaps >= 250 ms between envelopes)
and summarise where request time went in each phase."""
import csv, sys, collections, statistics as st

ev = list(csv.DictReader(open(sys.argv[1]), delimiter='|'))
for e in ev:
    e['t0'] = int(e['ns_since_start']); e['dt'] = int(e['exec_time_ns']); e['t1'] = e['t0'] + e['dt']

env = sorted((e for e in ev if e['name'] == 'handle_envelope'), key=lambda e: e['t0'])
phases, cur = [], [env[0]]
for a, b in zip(env, env[1:]):
    if b['t0'] - max(x['t1'] for x in cur[-5:]) > 250e6:
        phases.append(cur); cur = []
    cur.append(b)
phases.append(cur)

names = ['pager::tx_lock_wait', 'pager::commit', 'wal::commit (fsync,write,fsync)', 'uring::fsync',
         'uring::file_buf_wait', 'pager::page_miss', 'uring::file_read', 'pager::checkpoint',
         'select::iterate_rows (tx held)', 'engine::insert', 'engine::select', 'send_frame', 'conn::write_lock_wait']
for i, ph in enumerate(phases):
    a, b = ph[0]['t0'], max(x['t1'] for x in ph)
    inside = [e for e in ev if a <= e['t0'] <= b]
    by = collections.defaultdict(list)
    for e in inside:
        by[e['name']].append(e['dt'])
    d = [x['dt'] for x in ph]
    # max number of envelopes in flight at once (distinct fibers)
    pts = sorted([(x['t0'], 1) for x in ph] + [(x['t1'], -1) for x in ph])
    c = m = 0
    for _, s in pts:
        c += s; m = max(m, c)
    print(f"--- phase {i}: {len(ph)} envelopes over {(b-a)/1e6:.0f} ms, fibers={len(set(x['thread'] for x in ph))}, "
          f"max in-flight={m}, envelope p50={st.median(d)/1e3:.0f}us max={max(d)/1e3:.0f}us")
    for n in names:
        if by[n]:
            v = by[n]
            print(f"     {n:34s} n={len(v):5d} sum={sum(v)/1e6:8.1f}ms mean={st.mean(v)/1e3:8.1f}us p50={st.median(v)/1e3:8.1f}us max={max(v)/1e3:8.1f}us")
