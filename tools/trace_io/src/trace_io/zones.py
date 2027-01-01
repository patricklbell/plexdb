import csv


def report(args):
    with open(args.zones, newline="") as f:
        rows = sorted(csv.DictReader(f, delimiter="|"), key=lambda r: -int(r["total_ns"]))
    for r in rows[:args.n]:
        print(f"{r['name'][:38]:38s} n={int(r['counts']):7d} total={int(r['total_ns'])/1e6:9.1f}ms "
              f"mean={float(r['mean_ns'])/1e3:9.1f}us min={int(r['min_ns'])/1e3:8.1f} max={int(r['max_ns'])/1e3:9.1f}us")
