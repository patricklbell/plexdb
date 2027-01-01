import contextlib
import io
import tempfile
import unittest
from types import SimpleNamespace

from trace_io import bottleneck, commits, phases

MS = 1_000_000


def run(report, events):
    with tempfile.NamedTemporaryFile("w", suffix=".csv") as f:
        f.write("name|src_file|src_line|ns_since_start|exec_time_ns|thread|value\n")
        for name, start_ms, duration_ms, *value in events:
            f.write(f"{name}|a.cpp|1|{start_ms * MS}|{duration_ms * MS}|1|{value[0] if value else ''}\n")
        f.flush()
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            report(SimpleNamespace(events=f.name))
        return out.getvalue()


class BottleneckTest(unittest.TestCase):
    def test_disk(self):
        out = run(bottleneck.report, [("engine::execute", 0, 100), ("loop::file_submit", 0, 1),
                                      ("loop::epoll_wait", 10, 80), ("io::file_sync", 10, 80)])
        self.assertIn("disk wait   80.0%", out)
        self.assertIn("bottleneck: FILE I/O", out)

    def test_cpu_while_a_sync_is_in_flight(self):
        out = run(bottleneck.report, [("engine::execute", 0, 100), ("loop::file_submit", 0, 1), ("io::file_sync", 0, 100)])
        self.assertIn("bottleneck: CPU", out)

    def test_clients(self):
        out = run(bottleneck.report, [("engine::execute", 0, 100), ("loop::file_submit", 0, 1), ("loop::epoll_wait", 10, 80)])
        self.assertIn("bottleneck: THE CLIENTS", out)

    def test_synchronous_io_blocks_the_thread(self):
        out = run(bottleneck.report, [("engine::execute", 0, 100), ("io::file_sync", 10, 80)])
        self.assertIn("bottleneck: FILE I/O", out)

    def test_no_requests(self):
        with self.assertRaises(SystemExit):
            run(bottleneck.report, [("io::file_sync", 0, 1)])


class CommitsTest(unittest.TestCase):
    def test_flushes(self):
        out = run(commits.report, [("engine::execute", 0, 10), ("engine::execute", 0, 20),
                                   ("wal::commit (write,fsync)", 0, 5, "3 pages"), ("wal::commit (write,fsync)", 10, 5, "1")])
        self.assertIn("flushes per request: 1.000", out)
        self.assertIn("mean 2.00  1:1, 3:1", out)
        self.assertIn("flushing 50.0% of the time", out)


class PhasesTest(unittest.TestCase):
    def test_idle_gap_splits(self):
        out = run(phases.report, [("engine::execute", 0, 10), ("engine::execute", 5, 10), ("engine::execute", 400, 10)])
        self.assertIn("phase 0: 2 requests over 15 ms, at most 2 in flight", out)
        self.assertIn("phase 1: 1 requests over 10 ms, at most 1 in flight", out)


if __name__ == "__main__":
    unittest.main()
