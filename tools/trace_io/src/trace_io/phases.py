from trace_io.events import print_distribution, read_events, read_requests

IDLE_NS = 250_000_000
NAMES = ("pager::tx_lock_wait", "pager::commit_wait", "pager::batch_wait", "wal::commit (write,fsync)", "io::file_sync",
         "io::file_write", "io::file_read", "uring::file_buf_wait", "pager::page_miss", "pager::checkpoint",
         "engine::apply_write", "engine::select", "send_frame", "conn::write_lock_wait")


def split(requests):
    phases, end = [], None
    for r in requests:
        if end is None or r.start - end > IDLE_NS:
            phases.append([])
            end = r.end
        phases[-1].append(r)
        end = max(end, r.end)
    return phases


def max_in_flight(requests):
    count = most = 0
    for _, step in sorted([(r.start, 1) for r in requests] + [(r.end, -1) for r in requests]):
        count += step
        most = max(most, count)
    return most


def report(args):
    events = read_events(args.events)
    for i, phase in enumerate(split(read_requests(events))):
        start, end = phase[0].start, max(r.end for r in phase)
        print(f"phase {i}: {len(phase)} requests over {(end - start) / 1e6:.0f} ms, at most {max_in_flight(phase)} in flight")
        print_distribution("engine::execute", [r.duration for r in phase])
        for name in NAMES:
            print_distribution(name, [e.duration for e in events[name] if start <= e.start <= end])
