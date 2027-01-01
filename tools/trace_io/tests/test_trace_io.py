import contextlib
import io
import sys
import tempfile
import unittest
from unittest import mock

from trace_io.__main__ import main
from trace_io.intervals import combinations, union

MS = 1_000_000


def run(events, command, *args):
    with tempfile.NamedTemporaryFile("w", suffix=".csv") as f:
        f.write("name|src_file|src_line|ns_since_start|exec_time_ns|thread|value\n")
        for name, start_ms, duration_ms in events:
            f.write(f"{name}|a.cpp|1|{start_ms * MS}|{duration_ms * MS}|1|\n")
        f.flush()
        out = io.StringIO()
        with contextlib.redirect_stdout(out), mock.patch.object(sys, "argv", ["trace-io", command, f.name, *args]):
            main()
        return out.getvalue()


class TraceIoTest(unittest.TestCase):
    EVENTS = [("request", 0, 100), ("sleep", 10, 50), ("io::sync", 40, 40), ("io::write", 70, 20), ("request", 200, 100)]

    def test_union_joins_touching_spans(self):
        self.assertEqual(union([(5, 9), (0, 5), (12, 13)]), [[0, 9], [12, 13]])

    def test_combinations_cover_the_window_once(self):
        times = combinations([[0, 10], [20, 30]], [[[5, 25]], [[8, 22]]])
        self.assertEqual(times, {frozenset(): 10, frozenset({0}): 6, frozenset({0, 1}): 4})

    def test_overlap(self):
        out = run(self.EVENTS, "overlap", "sleep", "io::", "--during", "request")
        self.assertIn("window 0.200 s", out)
        self.assertIn("15.0%       30.0 ms  sleep\n", out)
        self.assertIn("10.0%       20.0 ms  sleep + io::\n", out)
        self.assertIn("15.0%       30.0 ms  io::\n", out)
        self.assertIn("60.0%      120.0 ms  (none)\n", out)

    def test_zones_counts_concurrent_time_once(self):
        out = run([("a", 0, 10), ("a", 0, 10), ("b", 10, 10)], "zones", "^a$")
        self.assertRegex(out, r"a +2 +20\.0 +50\.0% +10000\.0")
        self.assertNotRegex(out, r"\nb ")

    def test_start_and_end(self):
        self.assertIn("window 0.100 s, from 0.200 to 0.300 s", run(self.EVENTS, "zones", "--start", "0.2"))

    def test_unknown_zone(self):
        with self.assertRaises(SystemExit):
            run(self.EVENTS, "overlap", "nothing")


if __name__ == "__main__":
    unittest.main()
