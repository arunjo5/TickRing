#!/usr/bin/env python3
"""Paired Linux/veth development trials. The inputs, schedule and pass rules are fixed before TX."""
import argparse
import hashlib
import json
import os
import platform
import statistics
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
REPLAY = ROOT / "scripts/replay-netns.sh"
DAY_SHA256 = "5d81c2e14a0f748b29c674b6a342796932702034b4dd341e39e9a9ec5bac610f"
DAY_COUNT = 268_744_780
# Byte offset, length, message count and last minus first exchange timestamp (ns).
SLICES = {"regular": (2900020028, 1869636, 61377, 1999944904),
          "open": (226690229, 19832900, 527644, 999999241),
          "close": (8181969927, 22354929, 1013496, 999914613)}
PATHS = ("udp", "xdp")
QUANTILES = ("p50_ns", "p99_ns", "p999_ns")
LATE_PPM = 10_000
OVERRUN_PPM = 1_000
# Late packets may distort the tail even when average dispatch is on time.
# Cap their share at a tenth of the tail under comparison.
TAIL_PPM = {"p99_ns": 1_000, "p999_ns": 100}


@dataclass(frozen=True)
class Workload:
    name: str
    count: int
    rate: int = 0  # Zero selects exchange time.

    @property
    def latency(self):
        return self.name in SLICES or self.name == "paced"

    @property
    def mode(self):
        return "latency" if self.latency else "throughput"


def counters(section):
    fields = {}
    for line in section.splitlines():
        parts = line.split()
        if len(parts) == 2 and parts[0].isidentifier():
            key, value = parts
            if key in fields:
                raise ValueError(f"duplicate counter {key}")
            fields[key] = int(value) if value.isdecimal() else value
    return fields


def check_distribution(text, rx, count):
    ranks = [(count * q + 999) // 1000 for q in (500, 990, 999)]
    values = [rx[key] for key in QUANTILES]
    total, previous = 0, -1
    for line in text.splitlines():
        if line.startswith("latency_bin_ns "):
            lo, hi, n = map(int, line.split()[1:])
            width = 1 << max(0, lo.bit_length() - 5)
            if not previous < lo <= hi < 2**64 or lo % width or hi - lo + 1 != width or n <= 0:
                raise ValueError("invalid latency bin")
            for rank, value in zip(ranks, values):
                if total < rank <= total + n and not lo <= value <= hi:
                    raise ValueError("percentile outside its histogram bin")
            previous, total = hi, total + n
    if total != count or rx["latency_samples"] != count or rx["timestamp_errors"] or values != sorted(values):
        raise ValueError("invalid latency distribution")
    return values


def assess(text, status, case, path, warmup=False, settings=None):
    """Keep sender failures separate from loss. A clean receiver alone cannot certify a rate."""
    issues = []
    result = {"issues": issues, "exit": status}
    if status:
        issues.append("replay failed")
    try:
        if "unscored_profile" in text or "tx_checksum software" not in text.splitlines():
            raise ValueError("unexpected instrumentation or checksum mode")
        _, data = text.split("[sender]\n")
        sent, received = data.split(f"[{case.mode}]\n")
        tx = counters(sent)
        target, elapsed = tx["target_duration_ns"], tx["elapsed_ns"]
        packets, late, worst = tx["data_packets"], tx["sender_late_over_100us"], tx["sender_max_late_ns"]
        if not (0 < target <= elapsed and 0 < packets <= tx["messages"] <= DAY_COUNT and 0 <= late <= packets):
            raise ValueError("invalid sender timing")
        if case.rate and abs(target * case.rate - case.count * 10**9) > case.rate:
            raise ValueError("incorrect target rate")
        if not case.rate and target != SLICES[case.name][3]:
            raise ValueError("incorrect exchange schedule")
        if tx["send_start_ns"] <= 0 or not 0 <= tx["heartbeats"] <= elapsed // 10**9:
            raise ValueError("invalid sender clock or heartbeat count")
        if (worst > 100_000) != bool(late):
            raise ValueError("inconsistent sender lateness")
        result.update(sent_mps=tx["messages"] * 10**9 / elapsed, late_packets=late, packets=packets,
                      max_late_ns=worst)
        # Preserve sender evidence on loss even with old scripts that wrote
        # a unified diff of the two endpoint totals to stdout.
        rx = counters(received.partition("\n--- ")[0])
        deadline = target + target * OVERRUN_PPM // 10**6
        if not warmup:
            if late * 10**6 > packets * LATE_PPM:
                issues.append("sender late")
            if worst > max(1_000_000, deadline - target):
                issues.append("sender stall")
            if elapsed > deadline:
                issues.append("sender overrun")
        if tx["major_faults"] or rx["receiver_major_faults"]:
            issues.append("major fault")
        if settings is not None:
            if rx["batch"] != settings.batch or rx["wait"] != settings.wait:
                issues.append("unexpected receiver configuration")
            if path == "xdp" and rx["ring_size"] != settings.ring_size:
                issues.append("unexpected ring size")
            if path == "udp" and rx["receive_buffer"] < settings.rcvbuf:
                issues.append("socket buffer below request")
        if (tx["messages"] != case.count or tx["end_markers"] != 3 or rx["end_of_session"] != 1 or
                any(tx[k] != rx[k] for k in ("messages", "data_packets", "heartbeats", "end_markers"))):
            issues.append("incomplete delivery")
        types = {k[5:]: v for k, v in rx.items() if k.startswith("type_")}
        if sum(types.values()) != case.count:
            issues.append("decoded count")
        if case.count == DAY_COUNT:
            reference = counters((ROOT / "results/12302019.txt").read_text())
            if types != {k: v for k, v in reference.items() if len(k) == 1} or packets != 5_746_639:
                issues.append("full-day type or packet count")
        errors = ["gaps", "missing", "undelivered", "duplicates", "late", "malformed", "errors"]
        if case.latency or path == "xdp":
            action = "pass" if path == "udp" else "redirect"
            if (rx["xdp_action"] != action or rx["xdp_mode"] != "native" or rx["queue"] != 0 or
                    rx["xdp_matched"] != packets + tx["heartbeats"] + tx["end_markers"]):
                issues.append("XDP mode or ingress count")
            errors += ["stamp_collisions", "redirect_errors", "xdp_other_queue"]
        elif "xdp_mode" in rx:
            issues.append("unexpected UDP instrumentation")
        if path == "udp":
            errors += ["socket_drops", "truncated", "control_truncated"]
        else:
            if rx["bind_mode"] != "copy":
                issues.append("unexpected XSK mode")
            errors += ["checksum_errors", "invalid_frames", "rx_invalid_descs", "rx_ring_full",
                       "rx_fill_ring_empty_descs", "rx_dropped"]
        issues.extend(k for k in errors if rx[k])
        if status:
            return result  # Invalid receivers deliberately omit completion time and percentiles.
        finish = rx["last_decode_batch_ns"] - tx["send_start_ns"]
        if finish < target:
            raise ValueError("invalid receiver clock")
        span = max(elapsed, finish)
        result.update(completed_mps=case.count * 10**9 / span, drain_ns=span - elapsed)
        if case.latency:
            values = check_distribution(received, rx, case.count)
            if not issues and not warmup:
                result.update(zip(QUANTILES, values))
        elif not warmup and elapsed <= deadline < span:
            issues.append("receiver backlog")
    except (KeyError, ValueError, TypeError) as error:
        issues.append(f"invalid counters ({error})")
    return result


def schedule(cases, rounds):
    # A separate warm-up on each input, then paired AB / BA passes.
    for index, case in enumerate(cases):
        order = PATHS if index % 2 == 0 else PATHS[::-1]
        for trial in range(rounds + 1):
            for path in order if trial % 2 else order[::-1]:
                yield case, trial, path


def summarize(cases, rows, rounds):
    summary = {"latency_ns": {}, "rates": {}, "highest_tested_pass": dict.fromkeys(PATHS),
               "issues": {}, "tails_withheld": {}}
    blocked = set()
    for case in cases:
        group = [r for r in rows if r["workload"] == case.name]
        good = {}
        for path in PATHS:
            runs = [r for r in group if r["path"] == path]
            good[path] = (sorted(r["trial"] for r in runs) == list(range(rounds + 1))
                          and all(not r["issues"] for r in runs))
            if not good[path]:
                reasons = {reason for r in runs for reason in r["issues"]} or {"missing trial"}
                summary["issues"].setdefault(case.name, {})[path] = sorted(reasons)
                # Bad pacing leaves capacity unknown. Actual delivery failure
                # or backlog prevents claiming a higher sustained rate.
                if not case.latency and any(not s.startswith("sender ") for s in reasons):
                    blocked.add(path)
        measured = [r for r in group if r["trial"]]
        if case.latency:
            # Never select the cleaner path or pool messages across unrelated trials.
            paired = {}
            if all(good.values()):
                withheld = [q for q, ppm in TAIL_PPM.items()
                            if any(r["late_packets"] * 10**6 > ppm * r["packets"] for r in measured)]
                if withheld:
                    summary["tails_withheld"][case.name] = withheld
                for path in PATHS:
                    paired[path] = {q: None if q in withheld else
                                    statistics.median(r[q] for r in measured if r["path"] == path)
                                    for q in QUANTILES}
            summary["latency_ns"][case.name] = paired or None
        else:
            summary["rates"][case.rate] = good
            for path in PATHS:
                if good[path] and path not in blocked:
                    summary["highest_tested_pass"][path] = {
                        "target_mps": case.rate,
                        "min_completed_mps": min(r["completed_mps"] for r in measured if r["path"] == path)}
    return summary


def digest(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run(args, files, case, trial, path):
    source = files.get(case.name, args.day)
    is_udp = path == "udp"
    settings = dict(BUILD_DIR=args.build, RX_MODE=case.mode, RX_EXPECT=case.count,
                    RX_PATH="pass" if is_udp and case.latency else path,
                    TX_CPU=args.tx_cpu, RX_CPU=args.rx_cpu, TX_CHECKSUM="software",
                    RX_BATCH=args.batch, RX_WAIT=args.wait, RX_RCVBUF=args.rcvbuf if is_udp else "",
                    XDP_MODE="native", XDP_BIND="copy", XDP_RING=args.ring_size,
                    NAPI_CPU=args.napi_cpu if case.latency and args.napi_cpu is not None else "",
                    TICKRING_PROFILE="", MAX_LATE_PPM="")
    pacing = ["--rate", str(case.rate)] if case.rate else ["--speed", "1"]
    cmd = ["sudo", "env", *(f"{k}={v}" for k, v in settings.items()), str(REPLAY), str(source),
           *pacing, "--limit", str(case.count)]
    name = f"{case.name}-{trial}-{path}"
    print(name, end=" ", flush=True)
    proc = subprocess.run(cmd, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    (args.output / (name + ".log")).write_text(proc.stdout)
    if proc.stderr:
        (args.output / (name + ".err")).write_text(proc.stderr)
    row = assess(proc.stdout, proc.returncode, case, path, not trial, args)
    row.update(workload=case.name, trial=trial, path=path, command=cmd)
    print(", ".join(row["issues"]) or ("pass" if trial else "warm-up"), flush=True)
    return row


def options():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("day", type=Path, help="uncompressed December 30, 2019 ITCH file")
    p.add_argument("output", type=Path, help="new results directory")
    p.add_argument("--build", type=Path, default=ROOT / "build")
    p.add_argument("--host", help="physical CPU or VM host description when lscpu hides it")
    p.add_argument("--rates", type=int, nargs="*", default=[10_000_000, 20_000_000, 30_000_000,
                                                            40_000_000, 50_000_000, 60_000_000])
    p.add_argument("--latency", choices=[*SLICES, "paced"], nargs="*", default=[*SLICES, "paced"])
    p.add_argument("--latency-rate", type=int, default=10_000_000)
    p.add_argument("--limit", type=int, default=DAY_COUNT, help="prefix length for fixed-rate trials only")
    p.add_argument("--rounds", type=int, default=2, help="even number of scored runs per path")
    p.add_argument("--tx-cpu", type=int, default=2)
    p.add_argument("--rx-cpu", type=int, default=3)
    p.add_argument("--napi-cpu", type=int, help="pin threaded veth NAPI in paired latency trials")
    p.add_argument("--batch", type=int, default=8)
    p.add_argument("--wait", choices=("spin", "block"), default="spin")
    p.add_argument("--rcvbuf", type=int, default=16 * 1024 * 1024)
    p.add_argument("--ring-size", type=int, default=16384)
    a = p.parse_args()
    if (not (a.rates or a.latency) or a.rates != sorted(set(a.rates)) or
            len(a.latency) != len(set(a.latency)) or not 1 <= a.limit <= DAY_COUNT or
            any(not 1 <= r <= 10**9 for r in [*a.rates, a.latency_rate])):
        p.error("choose distinct workloads, increasing rates in 1..1e9 and a valid prefix")
    if a.rounds < 2 or a.rounds % 2 or not 1 <= a.batch <= 64 or not 1 <= a.rcvbuf < 2**31:
        p.error("need even rounds >= 2, batch 1..64 and a positive socket buffer")
    if not 64 <= a.ring_size <= 32768 or a.ring_size & (a.ring_size - 1):
        p.error("ring size must be a power of two in 64..32768")
    cpus = [a.tx_cpu, a.rx_cpu] + ([] if a.napi_cpu is None else [a.napi_cpu])
    if len(cpus) != len(set(cpus)) or not set(cpus) <= os.sched_getaffinity(0):
        p.error("choose distinct available CPUs for TX, RX and optional NAPI")
    return a


def main():
    args = options()
    if digest(args.day) != DAY_SHA256:
        sys.exit("expected the pinned uncompressed 12302019 sample")
    cases = [Workload(k, SLICES[k][2]) if k in SLICES else Workload(k, args.limit, args.latency_rate)
             for k in args.latency]
    cases.extend(Workload(f"rate-{r}", args.limit, r) for r in args.rates)
    files_to_check = [args.build / f for f in ("udp-recv", "xdp-recv", "feed.bpf.o", "itch-replay")]
    files_to_check.extend((Path(__file__), REPLAY, ROOT / "results/12302019.txt"))
    hashes = {p: digest(p) for p in files_to_check}
    args.output.mkdir(parents=True)
    cpu = subprocess.check_output(["lscpu"], text=True, env={**os.environ, "LC_ALL": "C"})
    model = next((s.split(":", 1)[1].strip() for s in cpu.splitlines() if s.startswith("Model name:")), "-")
    manifest = dict(args=vars(args), utc=datetime.now(timezone.utc).isoformat(),
                    cpu=args.host or model, cpu_count=os.cpu_count(),
                    kernel=platform.release(), machine=platform.machine(), nic="veth MTU 1500",
                    xdp="native, queue 0, copy, detached for UDP throughput",
                    clock="XDP entry to post-decode CLOCK_MONOTONIC", tx_checksum="software",
                    late_ppm=LATE_PPM, overrun_ppm=OVERRUN_PPM, day_sha256=DAY_SHA256,
                    tail_ppm=TAIL_PPM, sha256={p.name: h for p, h in hashes.items()})
    (args.output / "manifest.json").write_text(json.dumps(manifest, default=str, indent=2) + "\n")
    (args.output / "cpu.txt").write_text(cpu)
    rows = []
    with tempfile.TemporaryDirectory() as tmp, args.day.open("rb") as day, \
            (args.output / "trials.jsonl").open("w") as log:
        files = {}
        for key in args.latency:
            if key in SLICES:
                offset, length, _, _ = SLICES[key]
                day.seek(offset)
                files[key] = Path(tmp) / (key + ".itch")
                files[key].write_bytes(day.read(length))
        for case, trial, path in schedule(cases, args.rounds):
            row = run(args, files, case, trial, path)
            rows.append(row)
            print(json.dumps(row), file=log, flush=True)
            if "packets" not in row:
                sys.exit("missing sender evidence, see trial log and stderr")
    if any(digest(p) != h for p, h in hashes.items()):
        sys.exit("executables or harness changed during sweep, withholding summary")
    summary = summarize(cases, rows, args.rounds)
    summary["environment"] = {k: manifest[k] for k in ("cpu", "cpu_count", "kernel", "machine", "nic", "xdp", "clock")}
    summary["fixed_rate_messages"] = args.limit
    summary["latency_rate_mps"] = args.latency_rate if "paced" in args.latency else None
    summary["rounds_per_path"] = args.rounds
    report = json.dumps(summary, indent=2)
    (args.output / "summary.json").write_text(report + "\n")
    print(report)
    return int(any(r["issues"] for r in rows))


if __name__ == "__main__":
    sys.exit(main())
