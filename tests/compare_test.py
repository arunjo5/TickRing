"""Replay small, deterministic endpoint reports through the benchmark scorer."""

import json
import shlex
import sys
import tempfile
import unittest
from unittest.mock import patch
from pathlib import Path
from types import SimpleNamespace

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "bench"))
from compare import (DAY_BYTES, DAY_COUNT, QUANTILES, ROOT, Workload, assess, check_line_rate,
                     counters, schedule, summarize)
from link import Link, endpoint, fixed_coalescing, run_pair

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
    def test_physical_line_rate(self):
        hosts = {"rx": {"speed_mbps": 25_000}, "tx": {"speed_mbps": 10_000}}
        for payload in (1422, 1472):
            check_line_rate([Workload("paced", DAY_COUNT, 30_000_000)], payload, hosts)
            with self.assertRaisesRegex(ValueError, "exceeds 10000"):
                check_line_rate([Workload("paced", DAY_COUNT, 40_000_000)], payload, hosts)

    def test_irq_migration(self):
        rows = [dict(workload=LATENCY.name, path=p, trial=t, issues=[], packets=10000, late_packets=0,
                     p50_ns=100, p99_ns=200, p999_ns=300, physical=True, xdp_cpus=[4])
                for _, t, p in schedule([LATENCY], 2)]
        self.assertTrue(summarize([LATENCY], rows, 2)["latency_ns"]["paced"])
        rows[-1]["xdp_cpus"] = [5]
        self.assertIsNone(summarize([LATENCY], rows, 2)["latency_ns"]["paced"])

    def test_independent_clocks(self):
        link = SimpleNamespace(tx_device="feed", rx_device="listen", source_port=18001,
                               checksum="offload", queue=3, bind="zero-copy")
        for path in ("udp", "xdp"):
            # Clock origins differ by much more than the 1ms replay duration.
            fields = dict(rx_device="listen", first_decode_batch_ns=100,
                          first_decode_batch_messages=1, last_decode_batch_ns=1_000_100)
            if path == "xdp":
                fields.update(queue=3, bind_mode="zero-copy")
            tx = dict(tx_device="feed", source_port=18001, multicast_loop=0, input_offset_bytes=0)

            def score(**changes):
                raw = report(RATE, path, tx, **{**fields, **changes})
                return assess(raw.replace("checksum software", "checksum offload"), 0, RATE, path, link=link)

            clean = score()
            self.assertFalse(clean["issues"])
            self.assertNotIn("drain_ns", clean)
            self.assertEqual(clean["rx_active_mps"], 1_000_000)
            self.assertFalse(score(first_decode_batch_ns=10**15, last_decode_batch_ns=10**15 + 10**6)["issues"])
            self.assertFalse(score(last_decode_batch_ns=1_001_100)["issues"])
            for k, v in [("first_decode_batch_ns", 0), ("first_decode_batch_messages", 0),
                         ("first_decode_batch_messages", 1001), ("last_decode_batch_ns", 100),
                         ("last_decode_batch_ns", 1_001_101), ("last_decode_batch_ns", 999_099),
                         ("rx_device", "other")]:
                self.assertTrue(score(**{k: v})["issues"], k)
            if path == "xdp":
                self.assertTrue(score(queue=0)["issues"])
                self.assertTrue(score(bind_mode="copy")["issues"])
            tx["elapsed_ns"] = 2_000_000
            self.assertEqual(score(last_decode_batch_ns=2_000_105)["issues"], ["sender overrun"])
            self.assertIn("receiver interval too long", score(last_decode_batch_ns=2_003_100)["issues"])
            tx["source_port"] += 1
            self.assertTrue(score()["issues"])

        rows = [dict(workload=c.name, path=p, trial=t, issues=[], sent_mps=10**6 - t,
                     rx_active_mps=10**6 + t) for c, t, p in schedule([RATE], 2)]
        rated = summarize([RATE], rows, 2)["highest_tested_pass"]
        self.assertEqual(rated["udp"], dict(target_mps=10**6, min_sent_mps=999998, min_rx_active_mps=1000001))

    def test_private_link(self):
        with tempfile.TemporaryDirectory() as tmp:
            args = SimpleNamespace(link=Path(tmp) / "link.json", build=Path("/a b"), day=Path("/day"),
                                   tx_cpu=2, rx_cpu=3)
            cfg = dict(tx=dict(ip="10.1.1.2", device="feed"), rx=dict(ip="10.1.1.3", device="listen"))
            args.link.write_text(json.dumps(cfg))
            with self.assertRaises(ValueError):
                Link(args)  # no second namespace
            cfg["tx"]["ssh"] = "sender"
            args.link.write_text(json.dumps(cfg))
            link = Link(args)
            self.assertFalse(link.restore_coalescing)
            args.link.write_text(json.dumps({**cfg, "rx": {**cfg["rx"], "restore_coalescing": "false"}}))
            with self.assertRaises(ValueError):
                Link(args)
            cmd = ["sha256sum", "/a b/itch-replay", "file's name"]
            self.assertEqual(shlex.split(link.tx(*cmd)[-1]), endpoint(cmd))
            for key, value in [("ip", "1.1.1.1"), ("ip", "10.1.1.3"), ("ssh", "-V")]:
                args.link.write_text(json.dumps({**cfg, "tx": {**cfg["tx"], key: value}}))
                with self.assertRaises(ValueError):
                    Link(args)

    def test_coalescing_on_attach(self):
        initial = "Adaptive RX: off  TX: off\nrx-usecs:\t2\ntx-usecs:\t20"
        reset = "Adaptive RX: on  TX: on\nrx-usecs: 50\ntx-usecs: 50"
        self.assertEqual(fixed_coalescing(initial), (2, 20))
        for invalid in (None, reset, initial.replace("20", "n/a"), initial.replace("TX: off", "TX: on")):
            with self.assertRaises(ValueError):
                fixed_coalescing(invalid)
        link = Link.__new__(Link)
        link.rx_device, link.rx_ns, link.coalescing = "eth0", None, initial
        with patch("link.subprocess.check_output") as query, patch("link.subprocess.run") as write:
            query.side_effect = [initial, reset, initial, reset, reset]
            self.assertEqual(link.ensure_coalescing(), initial)
            write.assert_not_called()
            self.assertEqual(link.ensure_coalescing(), initial)
            self.assertEqual(write.call_args.args[0], endpoint(["ethtool", "-C", "eth0", "adaptive-rx",
                             "off", "adaptive-tx", "off", "rx-usecs", "2", "tx-usecs", "20"]))
            with self.assertRaisesRegex(OSError, "could not restore"):
                link.ensure_coalescing()

    def test_full_day_gate(self):
        case = Workload("verify", DAY_COUNT, 5_000_000)
        reference = counters((ROOT / "results/12302019.txt").read_text())
        types = {f"type_{k}": n for k, n in reference.items() if len(k) == 1}
        link = SimpleNamespace(tx_device="feed", rx_device="listen", source_port=18001,
                               checksum="software", queue=0, bind="copy", payload=1422)
        for path in ("udp", "xdp"):
            target = DAY_COUNT * 200
            tx = dict(tx_device="feed", source_port=18001, multicast_loop=0, input_offset_bytes=0,
                      input_bytes=DAY_BYTES, messages=DAY_COUNT, data_packets=5954214,
                      target_duration_ns=target, elapsed_ns=target)
            rx = dict(rx_device="listen", messages=DAY_COUNT, data_packets=5954214, xdp_matched=5954217,
                      reference_messages=DAY_COUNT, matched_prefix_bytes=DAY_BYTES, first_decode_batch_ns=10,
                      first_decode_batch_messages=40, last_decode_batch_ns=target, **types)
            raw = report(case, path, tx, **rx)
            self.assertFalse(assess(raw, 0, case, path, True, link=link)["issues"])
            for key in ("matched_prefix_bytes", "reference_messages", "input_bytes", "data_packets"):
                bad = "".join(f"{key} 1\n" if line.startswith(key + " ") else line
                              for line in raw.splitlines(keepends=True))
                self.assertTrue(assess(bad, 0, case, path, True, link=link)["issues"])

    def test_no_replay_before_ready(self):
        with tempfile.TemporaryDirectory() as tmp:
            flag = Path(tmp) / "dispatched"
            rx = [sys.executable, "-c", "import sys; sys.exit('cannot attach')"]
            tx = [sys.executable, "-c", "import sys; print('prepared', flush=True); "
                  "sys.stdin.readline() == 'go\\n' and open(sys.argv[1], 'w').close()", str(flag)]
            proc = run_pair(rx, tx, "software", "latency", 3)
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("cannot attach", proc.stderr)
            self.assertFalse(flag.exists())

    def test_timeout_stops_dispatch(self):
        rx = [sys.executable, "-c", "import time; print('ready 18000', flush=True); time.sleep(1)"]
        tx = [sys.executable, "-c", "import time; print('prepared', flush=True); "
              "assert input() == 'go'; time.sleep(1); print('late dispatch')"]
        proc = run_pair(rx, tx, "software", "latency", 0.1)
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("timed out", proc.stderr)
        self.assertNotIn("late dispatch", proc.stdout)

    def test_sender_failure_keeps_both_logs(self):
        rx = [sys.executable, "-c", "import time; print('ready 18000', flush=True); "
              "time.sleep(0.12); print('missing 100')"]
        tx = [sys.executable, "-c", "import sys; print('prepared', flush=True); "
              "assert input() == 'go'; print('messages 0'); sys.exit('send failed')"]
        proc = run_pair(rx, tx, "software", "latency", 3)
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("send failed", proc.stderr)
        self.assertIn("messages 0", proc.stdout)
        self.assertIn("missing 100", proc.stdout)

    def test_sender_preparation_precedes_receiver(self):
        with tempfile.TemporaryDirectory() as tmp:
            flag = Path(tmp) / "prepared"
            tx = [sys.executable, "-c", "import sys, time; time.sleep(.2); open(sys.argv[1], 'w').close(); "
                  "print('prepared', flush=True); assert input() == 'go'", str(flag)]
            rx = [sys.executable, "-c", "import os, sys, time; assert os.path.exists(sys.argv[1]); "
                  "print('ready 18000', flush=True); time.sleep(.2)", str(flag)]
            proc = run_pair(rx, tx, "software", "latency", 3)
            self.assertEqual(proc.returncode, 0, proc.stderr)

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
