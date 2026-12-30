"""Unscored arrival reports can be checked without a NIC or a capture."""

import sys
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "bench"))
from compare import counters
from ingress import check_ingress


def report(*bins, packets=10):
    return (f"ready 18000\nunscored_profile ingress\ningress_samples {packets}\ningress_errors 0\n"
            + "".join(f"ingress_bin_ms {row}\n" for row in bins))


class ArrivalDiagnostics(unittest.TestCase):
    def test_matching(self):
        raw = report("0 7 7", "119999 3 3")
        self.assertEqual(check_ingress(raw, counters(raw), 10), dict(
            peak_planned_packets_per_ms=7, peak_observed_packets_per_ms=7, max_cumulative_gap_packets=0, shifted_packets=0))

    def test_shifted_in_both_directions(self):
        # Cumulative planned minus observed is 1, 3, -4, 0 at the four boundaries.
        raw = report("0 4 3", "1 2 0", "4 0 7", "5 4 0")
        self.assertEqual(check_ingress(raw, counters(raw), 10), dict(
            peak_planned_packets_per_ms=4, peak_observed_packets_per_ms=7, max_cumulative_gap_packets=4, shifted_packets=7))

    def test_bad_metadata(self):
        raw = report("0 10 10")
        rx = counters(raw)
        for line in ("unscored_profile ingress", "ingress_samples 10", "ingress_errors 0"):
            for replacement in ("", line + " extra", line + "\n" + line, line.split()[0] + " other"):
                with self.subTest(line=line, replacement=replacement), self.assertRaises(ValueError):
                    check_ingress(raw.replace(line, replacement), rx, 10)
        for bad in ({}, dict(rx, unscored_profile="perf"), dict(rx, ingress_errors=1), dict(rx, ingress_errors="0"),
                    dict(rx, ingress_samples=9), dict(rx, ingress_samples="10")):
            with self.subTest(counters=bad), self.assertRaises(ValueError):
                check_ingress(raw, bad, 10)
        with self.assertRaises(ValueError):
            check_ingress(raw, rx, 9)
        with self.assertRaises(ValueError):
            check_ingress(report(packets=0), dict(ingress_samples=0, ingress_errors=0), 0)

    def test_bad_bins(self):
        for bins in ((), ("1 10 10",), ("0 0 10", "1 10 0"), ("0 10 0", "1 0 10"),
                     ("0 1 1", "0 9 9"), ("0 3 3", "2 3 3", "1 4 4"),
                     ("0 1 1", "120000 9 9"), ("0 10 10", "1 0 0"), ("0 9 10",), ("0 10 11",),
                     ("0 11 9", "1 -1 1"), ("0 10 10", "1 0"), ("0 10 10 extra",),
                     ("0 10 10", "x 0 1"), ("0 +10 10",), ("0 10 1_0",)):
            raw = report(*bins)
            with self.subTest(bins=bins), self.assertRaises(ValueError):
                check_ingress(raw, counters(raw), 10)


if __name__ == "__main__":
    unittest.main()
