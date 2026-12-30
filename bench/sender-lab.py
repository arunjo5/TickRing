#!/usr/bin/env python3
"""Unscored Linux veth diagnostics. Change the sender only, always receive with udp-recv."""
import argparse
import json
import os
import platform
import secrets
import signal
import subprocess
import sys
from contextlib import ExitStack, contextmanager
from pathlib import Path

sys.dont_write_bytecode = True
import compare
from link import PORT, run_pair

SRC, DST = "192.0.2.1", "192.0.2.2"
TX, RX = (f"tickring-lab-{side}-{os.getpid()}" for side in ("tx", "rx"))


class SenderCase(compare.Workload):
    # Preserve the exchange schedule without adding receiver instrumentation.
    latency = False


@contextmanager
def veth():
    def run(*cmd):
        subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)

    with ExitStack() as stack:
        for ns in TX, RX:
            run("ip", "netns", "add", ns)
            stack.callback(run, "ip", "netns", "del", ns)
        run("ip", "-n", TX, "link", "add", "feed", "type", "veth", "peer", "name", "listen", "netns", RX)
        for ns, device, addr in [(TX, "feed", SRC), (RX, "listen", DST)]:
            run("ip", "-n", ns, "addr", "add", addr + "/30", "dev", device)
            run("ip", "-n", ns, "link", "set", device, "mtu", "1500", "up")
        run("ip", "netns", "exec", TX, "ethtool", "-K", "feed", "tx", "off")
        yield


def profile_report(prefix, binary, sent):
    # Match CLOCK_MONOTONIC used by both replay engines. Drop inspection,
    # frame setup, waiting for the receiver, final drain and EOS from perf.
    start = sent["send_start_ns"]
    window = ",".join(f"{t // 10**9}.{t % 10**9:09d}" for t in (start, start + sent["elapsed_ns"]))
    with open(prefix + ".txt", "w") as out:
        subprocess.run(["perf", "report", "-i", prefix + ".data", "--stdio", "--no-children",
                        "--comms", binary, "--time", window, "--percentage", "relative",
                        "--percent-limit", "0", "-n"], check=True, stdout=out)
    lines = Path(prefix + ".txt").read_text().splitlines()
    if not any("%" in line and line.lstrip()[:1].isdigit() for line in lines):
        raise RuntimeError(f"no sender samples in {window}, increase the prefix length")


def trial(args, case, repeat, backend):
    perf = repeat == "perf"
    label = f"{case.name}-{repeat}-{backend}"
    prefix = str(args.output / label)
    binary = "itch-replay" if backend == "udp" else "xdp-replay"
    session = secrets.token_hex(5)
    offset = 0 if case.rate else compare.SLICES[case.name][0]
    tx = ["ip", "netns", "exec", TX]
    subprocess.run([*tx, "ping", "-I", "feed", "-c", "1", "-W", "1", DST],
                   check=True, stdout=subprocess.DEVNULL)
    if perf:
        tx += ["perf", "record", "--clockid", "mono", "-e", "cpu-clock", "-F", "997", "-o", prefix + ".data", "--"]
    tx += ["taskset", "-c", args.tx_cpu, args.build / binary, args.day, DST, PORT, "--device", "feed",
           "--interface", SRC, "--source-port", 18001, "--session", session, "--offset", offset,
           "--limit", case.count, "--batch", args.batch, "--wait-start"]
    tx += ["--rate", case.rate] if case.rate else ["--speed", 1]
    if backend == "xdp":
        tx += ["--bind", "copy", "--queue", 0]
    rx = ["ip", "netns", "exec", RX, "taskset", "-c", args.rx_cpu, args.build / "udp-recv", DST,
          PORT, "--device", "listen", "--expect", case.count, "--session", session, "--timeout-ms", 5000,
          "--wait", "spin", "--batch", 8, "--rcvbuf", 16777216]
    proc = run_pair(list(map(str, rx)), list(map(str, tx)), "software", "throughput", 60)
    Path(prefix + ".log").write_text("unscored_profile sender-lab\n" + proc.stdout)
    if proc.stderr:
        Path(prefix + ".err").write_text(proc.stderr)

    # Reuse the production pacing and loss gates, even on the unscored bursts.
    # All processes run on one VM, so completion includes the last decode.
    controls = {"tx_bind": "copy"} if backend == "xdp" else {}
    row = compare.assess(proc.stdout, proc.returncode, case, "udp", warmup=(repeat == 0), **controls)
    row.update(workload=case.name, repeat=repeat, sender=binary, unscored=True, command=proc.args)
    sent_text, received = proc.stdout.split("[sender]\n")[1].split("[throughput]\n")
    sent, recv = compare.counters(sent_text), compare.counters(received)
    for key in ("sender_cpu_us", "sendmmsg_calls", "tx_kicks", "tx_busy", "tx_waits",
                "tx_unreaped_peak", "major_faults", "minor_faults"):
        if key in sent:
            row[key] = sent[key]
    for key in ("missing", "gaps", "duplicates", "socket_drops", "receiver_cpu_us"):
        row[key] = recv.get(key)
    with (args.output / "trials.jsonl").open("a") as log:
        print(json.dumps(row), file=log)
    print(label, f"late>100us={row.get('late_packets')}/{row.get('packets')}",
          f"max_ns={row.get('max_late_ns')} missed={row['missing']} cpu_us={row.get('sender_cpu_us')}",
          ", ".join(row["issues"]) or ("warm-up" if repeat == 0 else "clean"), flush=True)
    if perf and "elapsed_ns" in sent:
        profile_report(prefix, binary, sent)
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("day", type=Path)
    parser.add_argument("output", type=Path, help="new directory")
    parser.add_argument("--build", type=Path, default=compare.ROOT / "build")
    parser.add_argument("--baseline", action="store_true", help="only itch-replay")
    parser.add_argument("--perf", action="store_true", help="also record a separate profile per workload and sender")
    parser.add_argument("--rounds", type=int, default=2, help="repetitions per sender after warm-up")
    parser.add_argument("--batch", type=int, choices=range(1, 65), metavar="1..64", default=32,
                        help="sender preparation and submission cap for both transports")
    parser.add_argument("--limit", type=int, default=5_000_000, help="prefix length for packed rates only")
    parser.add_argument("--rates", type=int, nargs="*", default=[5_000_000, 16_000_000, 18_000_000])
    parser.add_argument("--bursts", choices=compare.SLICES, nargs="*", default=["open", "close"])
    parser.add_argument("--tx-cpu", type=int, default=2)
    parser.add_argument("--rx-cpu", type=int, default=3)
    args = parser.parse_args()
    cpus = {args.tx_cpu, args.rx_cpu}
    if os.geteuid() or len(cpus) != 2 or not cpus <= os.sched_getaffinity(0):
        parser.error("run as root with two distinct available CPUs")
    if (args.rounds < 1 or not 1 <= args.limit <= compare.DAY_COUNT or not (args.rates or args.bursts)
            or len(set(args.bursts)) != len(args.bursts) or len(set(args.rates)) != len(args.rates)
            or any(not 1 <= r <= 10**9 or args.limit > 30 * r for r in args.rates)):
        parser.error("choose unique workloads, positive rounds and at most 30 seconds per paced prefix")
    if compare.digest(args.day) != compare.DAY_SHA256:
        parser.error("expected the pinned uncompressed 12302019 day")
    bins = ["udp-recv", "itch-replay"] + ([] if args.baseline else ["xdp-replay"])
    manifest = dict(platform=platform.platform(), link="veth, MTU 1500, software checksums",
                    unscored=True, day_sha256=compare.DAY_SHA256, args=vars(args),
                    sha256={b: compare.digest(args.build / b) for b in bins})
    args.output.mkdir()
    (args.output / "manifest.json").write_text(json.dumps(manifest, indent=2, default=str) + "\n")
    cases = [SenderCase(k, compare.SLICES[k][2]) for k in args.bursts]
    cases.extend(SenderCase(f"rate-{r}", args.limit, r) for r in args.rates)
    senders = ["udp"] if args.baseline else ["udp", "xdp"]
    failed = False
    with veth():
        for case, repeat, backend in compare.schedule(cases, args.rounds):
            if backend in senders:
                row = trial(args, case, repeat, backend)
                failed |= bool(row["issues"])
        if args.perf:
            for case in cases:
                for backend in senders:
                    failed |= bool(trial(args, case, "perf", backend)["issues"])
    return int(failed)


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, signal.default_int_handler)
    sys.exit(main())
