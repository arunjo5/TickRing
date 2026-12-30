#!/usr/bin/env python3
"""Repeat the Toronto comparison on two prepared Linux hosts. Run this on RX."""
import argparse
import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
RATES = (16, 18, 20, 22, 24)
LOWER = (12, 14, 15)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("link", type=Path, help="private link JSON as in bench/LINK.md")
    p.add_argument("output", type=Path, help="new output directory")
    p.add_argument("--tx-cpu", type=int, default=6)
    p.add_argument("--rx-cpu", type=int, default=6)
    p.add_argument("--baseline", action="store_true", help="repeat the original 2,048-descriptor comparison")
    p.add_argument("--both-senders", action="store_true", help="also measure the socket sender and arrival bins")
    a = p.parse_args()
    config = json.loads(a.link.read_text())
    if "ssh" not in config["tx"] or config.get("bind") != "zero-copy":
        p.error("expected a two-host link with zero-copy RX")
    if any(config[side].get("restore_coalescing") is not True for side in ("rx", "tx")):
        p.error("set fixed timers and enable restore_coalescing on both hosts")
    config["rx"]["wakeup"] = "explicit" if a.baseline else "implicit"
    a.output.mkdir(parents=True)
    links = {}
    for name in ("udp", "xdp"):
        tx = dict(config["tx"])
        tx.pop("bind", None)
        tx.pop("queue", None)
        if name == "xdp":
            tx.update(bind="zero-copy", queue=config["tx"].get("queue", 0))
        links[name] = a.output / (name + ".json")
        links[name].write_text(json.dumps(dict(config, tx=tx)) + "\n")

    def targets(rates):
        return [str(r * 1_000_000) for r in rates]

    def sweep(name, sender, *options):
        dest = a.output / name
        cmd = [sys.executable, ROOT / "bench/compare.py", ROOT / "build/day.itch", dest,
               "--link", links[sender], "--tx-cpu", str(a.tx_cpu), "--rx-cpu", str(a.rx_cpu), *options]
        rc = subprocess.run(cmd).returncode
        # A valid negative result has evidence. Setup failures abort the sweep.
        if dest.is_dir():
            (dest / "link.json").write_bytes(links[sender].read_bytes())
        if "--ingress" in options:
            trials = dest / "trials.jsonl"
            if not trials.is_file() or len(trials.read_text().splitlines()) != 9:
                sys.exit(f"incomplete {name} diagnostics")
        elif not (dest / "summary.json").is_file():
            sys.exit(f"incomplete {name} sweep")
        return rc

    senders = ("xdp", "udp") if a.both_senders else ("xdp",)
    rejected = False
    if a.both_senders:
        for sender in senders:
            rejected |= bool(sweep("ingress-" + sender, sender, "--ingress", "--latency", "open", "close", "paced",
                                   "--latency-rate", "18000000", "--limit", "20000000", "--rates"))
    for sender in senders:
        rates = RATES if a.baseline else (*RATES, 25)
        name = sender + ("-main" if a.baseline else "-tuned")
        rejected |= bool(sweep(name, sender, "--latency", "open", "close", "paced",
                               "--latency-rate", "5000000", "--verify-rate", "10000000",
                               "--rates", *targets(rates)))
    if a.baseline and a.both_senders:
        rejected |= bool(sweep("udp-lower", "udp", "--latency", "--verify-rate", "10000000",
                               "--rates", *targets(LOWER)))
    if not a.baseline:
        report = json.loads((a.output / "xdp-tuned/summary.json").read_text())
        if all(report["rates"]["25000000"][path] for path in ("udp", "xdp")):
            rejected |= bool(sweep("xdp-upper", "xdp", "--latency", "--verify-rate", "10000000",
                                   "--rates", *targets((26, 27))))
    if rejected:
        sys.exit("one or more workloads failed, see each summary and trials.jsonl")


if __name__ == "__main__":
    main()
