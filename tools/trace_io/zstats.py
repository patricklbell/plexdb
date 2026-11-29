import csv, sys
r = list(csv.DictReader(open(sys.argv[1]), delimiter='|'))
r.sort(key=lambda x: -int(x['total_ns']))
for x in r[:int(sys.argv[2]) if len(sys.argv) > 2 else 30]:
    print(f"{x['name'][:38]:38s} n={int(x['counts']):7d} total={int(x['total_ns'])/1e6:9.1f}ms "
          f"mean={float(x['mean_ns'])/1e3:9.1f}us min={int(x['min_ns'])/1e3:8.1f} max={int(x['max_ns'])/1e3:9.1f}us")
