#!/usr/bin/env python3
"""Unscored sampling on the sender. Run on RX after verifying the physical link."""
import json
import os
import re
import subprocess
import sys

sys.dont_write_bytecode = True
import compare as c
from link import Link


def stamp(ns):
    return f"{ns // 10**9}.{ns % 10**9:09d}"


def profile(link, case, irq):
    a = link.args
    out = a.output / case.name
    out.mkdir()
    directory = subprocess.check_output(link.tx("mktemp", "-d", "/tmp/tickring.XXXXXXXX"),
                                        text=True, timeout=30).strip()
    if not re.fullmatch(r"/tmp/tickring\.[a-zA-Z0-9]{8}", directory):
        sys.exit("unexpected temporary directory")
    data = directory + "/sender.data"
    try:
        prefix = ["perf", "record", "-a", "-C", f"{a.tx_cpu},{irq}", "--clockid", "mono",
                  "-F", "997", "-e", "cpu-clock", "-o", data, "--"]
        offset = c.SLICES[case.name][0] if case.name in c.SLICES else 0
        # Use the same receiver for both senders. The perf process wraps TX only.
        proc = link.run(case, "udp", offset, tx_prefix=prefix)
        (out / "trial.log").write_text("unscored_profile perf\n" + proc.stdout)
        (out / "trial.err").write_text(proc.stderr)
        row = c.assess(proc.stdout, proc.returncode, case, "udp", False, a, link)
        (out / "trial.json").write_text(json.dumps(dict(unscored_profile="perf", **row), indent=2) + "\n")
        print(case.name, row["issues"] or "complete", flush=True)
        # A burst may overrun RX even though TX finished. Retain its samples
        # and loss report together, outside the scored benchmark.
        if "packets" not in row:
            sys.exit("missing sender evidence, inspect the profile log")
        tx = c.counters(proc.stdout.split("[sender]\n")[1].split(f"[{case.mode}]\n")[0])
        if tx["messages"] != case.count or tx["end_markers"] != 3:
            sys.exit("incomplete sender run")
        start = tx["send_start_ns"]
        stop = start + tx["elapsed_ns"] + tx.get("tx_data_drain_ns", 0)
        window = f"{stamp(start)},{stamp(stop)}"
        (out / "window.txt").write_text(window + "\n")
        for scope, filters in [("sender", ["-C", a.tx_cpu, "--comms", link.sender]), ("irq", ["-C", irq])]:
            cmd = link.tx("env", "LC_ALL=C", "perf", "report", "-i", data, "--stdio", "--no-children",
                          "--time", window, "--percentage", "relative", "--percent-limit", "0", "-n", *filters)
            report = subprocess.check_output(cmd, timeout=90, text=True)
            if not re.search(r"^\s*[0-9.]+%", report, re.M):
                sys.exit(f"no {scope} samples in the sender window")
            (out / f"{scope}.txt").write_text(report)
    finally:
        subprocess.run(link.tx("rm", "-f", "--", data), timeout=30, check=True)
        subprocess.run(link.tx("rmdir", "--", directory), timeout=30, check=True)


def main():
    a = c.options()
    irq = int(os.environ["IRQ_CPU"])
    if not a.link or a.lab or a.ingress or a.probe or irq < 0 or irq == a.tx_cpu or len(a.rates) != 1:
        sys.exit("set IRQ_CPU and supply a physical --link and one --rates target")
    link = Link(a)
    hosts, hashes = link.inspect(), link.hashes()
    if hashes["day"] != c.DAY_SHA256 or c.digest(a.day) != c.DAY_SHA256:
        sys.exit("wrong trading day")
    c.check_line_rate([c.Workload("day", c.DAY_COUNT, a.rates[0])], link.payload, hosts)
    perf = subprocess.check_output(link.tx("perf", "--version"), text=True, timeout=30).strip()
    a.output.mkdir(parents=True)
    method = dict(unscored_profile="perf", perf=perf, args=vars(a), hosts=hosts, tx=hashes,
                  irq_cpu=irq, sender=link.sender, bind=link.tx_bind, queue=link.tx_queue,
                  clock="TX CLOCK_MONOTONIC, dispatch start through data drain, 997 Hz cpu-clock")
    (a.output / "method.json").write_text(json.dumps(method, default=str, indent=2) + "\n")
    for k in ("open", "close"):
        profile(link, c.Workload(k, c.SLICES[k][2]), irq)
    profile(link, c.Workload("fixed", a.limit, a.rates[0]), irq)
    if hosts != link.inspect() or hashes != link.hashes():
        sys.exit("link or sender changed while profiling")


if __name__ == "__main__":
    main()
