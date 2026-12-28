"""Replay small, deterministic endpoint reports through the benchmark scorer."""

import sys
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "bench"))
from compare import QUANTILES, Workload, assess, schedule, summarize

RATE = Workload("rate-1000000", 1001, 1_000_000)
LATENCY = Workload("paced", RATE.count, RATE.rate)
# For 1,001 samples, nearest ranks 501, 991, and 1,000 end three separate bins.
BINS = """latency_bin_ns 512 543 501
latency_bin_ns 1024 1087 490
latency_bin_ns 2048 2175 9
latency_bin_ns 4096 4351 1
"""


def report(case, path, tx=None, **rx):
    common = dict(messages=1001, data_packets=100, heartbeats=0, end_markers=3)
    # Exactly 1% late packets and exactly 0.1% duration overrun.
    sender = dict(common, target_duration_ns=1001000, elapsed_ns=1002001, sender_late_over_100us=1,
                  sender_max_late_ns=100001, major_faults=0, send_start_ns=10000000)
    sender.update(tx or {})
    receiver = dict(common, type_A=1001, end_of_session=1, receiver_major_faults=0, last_decode_batch_ns=11002001,
                    gaps=0, missing=0, undelivered=0, duplicates=0, late=0, malformed=0, errors=0)
    if case.latency or path == "xdp":
        receiver.update(xdp_mode="native", queue=0, xdp_matched=103, stamp_collisions=0,
                        redirect_errors=0, xdp_other_queue=0, xdp_action="pass" if path == "udp" else "redirect")
    if path == "udp":
        receiver.update(socket_drops=0, truncated=0, control_truncated=0)
    else:
        receiver.update(bind_mode="copy", checksum_errors=0, invalid_frames=0, rx_invalid_descs=0,
                        rx_ring_full=0, rx_fill_ring_empty_descs=0, rx_dropped=0)
    if case.latency:
        receiver.update(latency_samples=1001, timestamp_errors=0, p50_ns=543, p99_ns=1024, p999_ns=2100)
    receiver.update(rx)

    def lines(fields):
        return "".join(f"{key} {value}\n" for key, value in fields.items())

    return ("tx_checksum software\n[sender]\n" + lines(sender) + f"[{case.mode}]\n" +
            lines(receiver) + (BINS if case.latency else ""))


class Benchmark(unittest.TestCase):
    def test_deadlines_and_drain(self):
        for path in ("udp", "xdp"):
            clean = assess(report(RATE, path), 0, RATE, path)
            self.assertFalse(clean["issues"])
            self.assertEqual(clean["drain_ns"], 0)
            self.assertAlmostEqual(clean["completed_mps"], 1001 * 10**9 / 1002001)
            for key, value in [("sender_late_over_100us", 2), ("elapsed_ns", 1002002),
                               ("target_duration_ns", 1000000), ("major_faults", 1),
                               ("messages", 99), ("messages", "?"), ("sender_max_late_ns", 1000001)]:
                self.assertTrue(assess(report(RATE, path, {key: value}), 0, RATE, path)["issues"], key)
            delayed = assess(report(RATE, path, last_decode_batch_ns=11002002), 0, RATE, path)
            self.assertTrue(delayed["issues"])
            self.assertEqual(delayed["drain_ns"], 1)
            self.assertLess(delayed["completed_mps"], delayed["sent_mps"])

    def test_invalid_reports(self):
        for path in ("udp", "xdp"):
            text = report(LATENCY, path)
            result = assess(text, 0, LATENCY, path)
            self.assertFalse(result["issues"])
            self.assertEqual([result[q] for q in QUANTILES], [543, 1024, 2100])
            bad = [text + "messages 1001\n", text.split("[latency]")[0], "unscored_profile perf\n" + text,
                   report(LATENCY, path, {"sender_late_over_100us": 2}),
                   text.replace(" 501\n", " 500\n"), text.replace("1024 1087", "543 1087"),
                   text.replace(" 9\n", " bad\n"), text.replace("tx_checksum software\n", "")]
            for key, value in [("gaps", 1), ("missing", 2), ("duplicates", 1), ("end_markers", 2),
                               ("timestamp_errors", 1), ("stamp_collisions", 1), ("p99_ns", 1088),
                               ("last_decode_batch_ns", 11000999), ("xdp_matched", 102), ("queue", 1),
                               ("xdp_mode", "generic"), ("latency_samples", 1000), ("type_A", 1000),
                               ("socket_drops" if path == "udp" else "rx_ring_full", 1)]:
                bad.append(report(LATENCY, path, **{key: value}))
            for candidate in bad:
                row = assess(candidate, 0, LATENCY, path)
                self.assertTrue(row["issues"], candidate)
                self.assertTrue(set(QUANTILES).isdisjoint(row))
            self.assertTrue(assess(text, 1, LATENCY, path)["issues"])
            warm = assess(text, 0, LATENCY, path, warmup=True)
            self.assertFalse(warm["issues"])
            self.assertTrue(set(QUANTILES).isdisjoint(warm))

    def test_sender_limit_is_not_a_receiver_limit(self):
        for path in ("udp", "xdp"):
            text = report(RATE, path, {"elapsed_ns": 2000000}, last_decode_batch_ns=12000001)
            result = assess(text, 0, RATE, path)
            self.assertEqual(result["issues"], ["sender overrun"])
            self.assertEqual(result["drain_ns"], 1)
            self.assertFalse(assess(text, 0, RATE, path, warmup=True)["issues"])

    def test_loss_keeps_sender_evidence(self):
        text = report(RATE, "udp", messages=1000, data_packets=99, type_A=1000, missing=1, socket_drops=1)
        diff = """--- /dev/fd/63
+++ /dev/fd/62
@@ -1,4 +1,4 @@
-messages 1001
-data_packets 100
+messages 1000
+data_packets 99
 heartbeats 0
 end_markers 3
"""
        for log in (text, text + diff):
            result = assess(log, 1, RATE, "udp")
            self.assertIn("socket_drops", result["issues"])
            self.assertIn("missing", result["issues"])
            self.assertEqual(result["packets"], 100)

    def test_mirrored_trials(self):
        cases = [LATENCY, RATE, Workload("rate-2000000", 1001, 2_000_000)]
        rows = [dict(workload=c.name, path=p, trial=t, issues=[], completed_mps=c.rate - t,
                     late_packets=0, packets=10000, p50_ns=100 + t, p99_ns=200 + t, p999_ns=300 + t)
                for c, t, p in schedule(cases, 2)]
        self.assertEqual([r["path"] for r in rows if r["trial"]], ["udp", "xdp", "xdp", "udp"] +
                         ["xdp", "udp", "udp", "xdp"] + ["udp", "xdp", "xdp", "udp"])
        result = summarize(cases, rows, 2)
        self.assertEqual(result["latency_ns"]["paced"]["xdp"]["p50_ns"], 101.5)
        # A single invalid measured run suppresses both sets of percentiles.
        rows[2]["issues"] = ["sender late"]
        self.assertIsNone(summarize(cases, rows, 2)["latency_ns"]["paced"])
        rows[2]["issues"] = []
        # Lose one warm-up and fail just one path at the top rate.
        rows = [r for r in rows if (r["workload"], r["path"], r["trial"]) != ("paced", "udp", 0)]
        for row in rows:
            if row["workload"] == cases[-1].name and row["path"] == "udp" and row["trial"] == 1:
                row["issues"] = ["gaps"]
        result = summarize(cases, rows, 2)
        self.assertIsNone(result["latency_ns"]["paced"])
        self.assertEqual(result["highest_tested_pass"]["udp"]["target_mps"], 1_000_000)
        self.assertEqual(result["highest_tested_pass"]["xdp"]["min_completed_mps"], 1_999_998)
        self.assertIsNone(summarize(cases, [], 2)["highest_tested_pass"]["xdp"])

    def test_tail_eligibility_is_paired(self):
        rows = [dict(workload=LATENCY.name, path=p, trial=t, issues=[], packets=10000, late_packets=0,
                     p50_ns=100, p99_ns=200, p999_ns=300) for _, t, p in schedule([LATENCY], 2)]
        for late, p99, p999 in [(1, 200, 300), (2, 200, None), (10, 200, None), (11, None, None)]:
            rows[-1]["late_packets"] = late
            result = summarize([LATENCY], rows, 2)["latency_ns"]["paced"]
            for path in ("udp", "xdp"):
                self.assertEqual(result[path], dict(p50_ns=100, p99_ns=p99, p999_ns=p999))

    def test_higher_pass_does_not_erase_loss(self):
        cases = [RATE, Workload("rate-2000000", 1001, 2_000_000)]
        rows = [dict(workload=c.name, path=p, trial=t, issues=[], completed_mps=c.rate)
                for c, t, p in schedule(cases, 2)]
        rows[2]["issues"] = ["missing"]
        result = summarize(cases, rows, 2)
        self.assertTrue(result["rates"][2_000_000]["udp"])
        self.assertIsNone(result["highest_tested_pass"]["udp"])
        self.assertEqual(result["highest_tested_pass"]["xdp"]["target_mps"], 2_000_000)


if __name__ == "__main__":
    unittest.main()
