import argparse

from trace_io import bottleneck, commits, disk_report, disk_sample, load, phases, sync_probe, zones


def main():
    parser = argparse.ArgumentParser(prog="trace-io")
    commands = parser.add_subparsers(required=True, metavar="command")

    def command(name, run, help):
        p = commands.add_parser(name, help=help)
        p.set_defaults(run=run)
        return p

    p = command("bottleneck", bottleneck.report, "is it the CPU, file I/O or the clients")
    p.add_argument("events", metavar="events.csv")
    p = command("commits", commits.report, "where a durable write spends its time")
    p.add_argument("events", metavar="events.csv")
    p = command("phases", phases.report, "the same per phase of `load`, split at idle gaps")
    p.add_argument("events", metavar="events.csv")
    p = command("zones", zones.report, "the zones with the most total time")
    p.add_argument("zones", metavar="zones.csv")
    p.add_argument("-n", type=int, default=30, help="how many (default %(default)s)")
    p = command("disk", disk_report.report, "what the block device did")
    p.add_argument("disk", metavar="disk.csv")
    p.add_argument("--transactions", type=int, default=0, help="also report per transaction")

    p = command("disk-sample", disk_sample.sample, "write disk.csv until interrupted")
    p.add_argument("device", help="e.g. nvme0n1")
    p.add_argument("out", metavar="disk.csv")
    p.add_argument("--period-us", type=int, default=500)
    p = command("sync-probe", sync_probe.probe, "cost of one write and sync per file setup, without plexdb")
    p.add_argument("directory", help="on the device to probe")
    p.add_argument("device", help="e.g. nvme0n1")
    p.add_argument("--iterations", type=int, default=1000)
    p.add_argument("--kib", type=int, default=24, help="per commit (default %(default)s)")
    p = command("load", load.drive, "drive a running server through distinct I/O phases")
    p.add_argument("port", type=int)
    p.add_argument("--requests", type=int, default=200, help="per phase (default %(default)s)")

    args = parser.parse_args()
    args.run(args)


if __name__ == "__main__":
    main()
