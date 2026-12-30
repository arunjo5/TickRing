#!/usr/bin/env python3
"""Recompute the Toronto measurements from the archived endpoint reports."""
import gzip
import json
from pathlib import Path
import re
import sys
import tarfile
from types import SimpleNamespace

HERE = Path(__file__).resolve().parent
sys.dont_write_bytecode = True
sys.path.insert(0, str(HERE.parents[1] / "bench"))
from evidence import check
from compare import DAY_COUNT, SLICES, Workload, assess, counters, digest


def check_build(name):
    report = (HERE / "build.txt").read_text()
    if f"{digest(HERE / name)}  {name}\n" not in report:
        raise ValueError(f"{name}: source manifest changed")


def check_sweep(name):
    m = check(HERE, name)
    build = (HERE / "build.txt").read_text()
    for binary in ("udp-recv", "xdp-recv", "feed.bpf.o", m["sender"]["binary"]):
        if f"{m['sha256'][binary]}  build/{binary}\n" not in build:
            raise ValueError(f"{name}: unexpected {binary} build")
    if m["sender"]["backend"] == "af_xdp":
        if f"{m['tx_sha256']['pass.bpf.o']}  build/pass.bpf.o\n" not in build:
            raise ValueError(f"{name}: unexpected TX program")
    # One combined data queue per host. Ignore unrelated interrupts, including
    # the flow director. XDP cannot report an ingress CPU for detached UDP.
    with tarfile.open(HERE / f"{name}.tar.gz") as archive:
        def queue(file):
            text = gzip.decompress(archive.extractfile(file).read()).decode()
            flow = re.findall(r"^\s*port\.[^:]*_x(?:on|off)[^:]*:\s+(\d+)$", text, re.M)
            if len(flow) != 44 or any(map(int, flow)):
                raise ValueError(f"{file}: missing or nonzero flow-control counters")
            row, = [line for line in text.splitlines() if line.endswith(" i40e-eth0-TxRx-0")]
            fields = row.split()
            if fields[0] != "64:":
                raise ValueError(f"{file}: unexpected data IRQ")
            return list(map(int, fields[1:1 + m["cpu_count"]]))

        for item in archive.getnames():
            if "-before-" in item and item.endswith(".txt.gz"):
                first, last = queue(item), queue(item.replace("-before-", "-after-"))
                active = [i for i, (a, b) in enumerate(zip(first, last, strict=True)) if a != b]
                if active != [8] or last[8] < first[8]:
                    raise ValueError(f"{item}: data IRQ moved or reset")
    return m


def check_pair():
    left, right = check_sweep("xdp-main"), check_sweep("udp-main")
    for key in ("endpoints", "day_sha256", "payload", "clock", "late_ppm", "overrun_ppm", "tail_ppm"):
        if left[key] != right[key]:
            raise ValueError(f"unmatched {key}")
    for key in ("xdp-recv", "udp-recv", "feed.bpf.o", "link.py", "inspect_link.py", "compare.py"):
        if left["sha256"][key] != right["sha256"][key]:
            raise ValueError(f"changed receiver or harness {key}")

    def args(m):
        return {k: v for k, v in m["args"].items() if k not in ("link", "output")}

    if (args(left) != args(right) or left["sender"]["bind"] != "zero-copy"
            or right["sender"]["backend"] != "udp"):
        raise ValueError("unexpected sender comparison")
    lower = check_sweep("udp-lower")
    if not (lower["endpoints"] == right["endpoints"] and lower["tx_sha256"] == right["tx_sha256"]
            and lower["sha256"] == right["sha256"]):
        raise ValueError("socket sender follow-up changed hosts or binaries")
    return left


def check_tuned(original):
    tuned = check_sweep("xdp-tuned")
    upper = check_sweep("xdp-upper")
    for key in ("endpoints", "tx_sha256", "sha256", "sender", "rx_wakeup", "clock", "payload"):
        if upper[key] != tuned[key]:
            raise ValueError(f"upper grid changed {key}")
    if (tuned["rx_wakeup"] != "implicit" or tuned["tx_sha256"] != original["tx_sha256"]
            or tuned["sha256"]["udp-recv"] != original["sha256"]["udp-recv"]
            or tuned["sha256"]["feed.bpf.o"] != original["sha256"]["feed.bpf.o"]):
        raise ValueError("unexpected tuned build or wakeup setting")
    for m, depth in ((original, 2048), (tuned, 8160)):
        ring = m["endpoints"]["rx"]["ethtool"].pop("-g").split("Current hardware settings:")[1]
        if not re.search(rf"^RX:\s+{depth}$", ring, re.M) or not re.search(r"^TX:\s+2048$", ring, re.M):
            raise ValueError("unexpected NIC ring depth")
    if original["endpoints"] != tuned["endpoints"]:
        raise ValueError("additional host settings changed")


def check_ports():
    # Compare packets with packets. A MoldUDP64 datagram can hold many messages.
    with tarfile.open(HERE / "counters.tar.gz") as archive:
        def read(name):
            return archive.extractfile("counters/" + name).read().decode()

        def delta(prefix, key):
            def at(instant):
                text = read(f"{prefix}-{instant}.txt")
                value, = re.findall(rf"^\s*{re.escape(key)}:\s+(\d+)$", text, re.M)
                return int(value)
            return at("after") - at("before")

        if not json.loads(read("setup.json"))["unscored"]:
            raise ValueError("diagnostics must be unscored")
        for name in ("open-udp", "open-xdp", "close-udp", "close-xdp"):
            log = read(name + ".log")
            sent, received = log.split("[sender]\n")[1].split("[latency]\n")
            tx, rx = counters(sent), counters(received)
            frames = tx["data_packets"] + tx["heartbeats"] + tx["end_markers"]
            missed = delta(name + "-rx", "rx_missed_errors")
            if not (frames == tx["tx_submitted"] == tx["tx_completed"]
                    == delta(name + "-tx", "port.tx_unicast") == delta(name + "-rx", "port.rx_unicast")
                    == rx["xdp_matched"] + missed and missed > 0 and rx["missing"] > 0
                    and not tx["tx_invalid_descs"] and not tx["tx_outstanding"]):
                raise ValueError(f"{name}: port or completion counts disagree")
            print(f"{name}: {frames} frames, {missed} missed before XDP, {rx['missing']} messages missing")


def check_tuning():
    # The implicit build here predates the CLI switch. Each directory
    # captures one diagnostic per workload, including the failures.
    baseline = (2048, 2, 16384, "normal")
    variants = [baseline, (8160, 2, 16384, "normal"), (2048, 10, 16384, "normal"),
                (2048, 2, 2048, "normal"), (2048, 2, 16384, "implicit"), baseline]
    with tarfile.open(HERE / "tune.tar.gz") as archive:
        link = SimpleNamespace(tx_device="eth0", rx_device="eth0", source_port=18001, payload=1472,
                               bind="zero-copy", queue=0, tx_bind="zero-copy", tx_queue=0, checksum="software")
        for i, settings in enumerate(variants):
            prefix = "tune/" + "-".join(map(str, [i, *settings])) + "/"

            def read(file):
                return archive.extractfile(prefix + file).read().decode()

            setup = json.loads(read("setup.json"))
            if not setup["unscored"] or tuple(setup["settings"]) != settings:
                raise ValueError(f"{prefix}unexpected tuning")
            args = SimpleNamespace(**setup["args"])
            missing = []
            for label in ("close-udp", "close-xdp", "open-xdp", "open-udp", "fixed-xdp"):
                work, path = label.split("-")
                case = (Workload(work, DAY_COUNT, 24_000_000) if work == "fixed"
                        else Workload(work, SLICES[work][2]))
                log = read(label + ".log")
                recorded = json.loads(read(label + ".json"))
                marker = "unscored_profile tuning\n"
                if not log.startswith(marker) or recorded.pop("unscored_profile") != "tuning":
                    raise ValueError(f"{label}: missing diagnostic marker")
                if assess(log[len(marker):], recorded["exit"], case, path, False, args, link) != recorded:
                    raise ValueError(f"{prefix}{label}: inconsistent counters")
                missing.append(counters(log.split(f"[{case.mode}]\n")[1])["missing"])
            print(f"{prefix} missing messages (close UDP/XDP, open XDP/UDP, packed XDP): {missing}")


def check_profiles():
    def samples(file):
        text = archive.extractfile(file).read().decode()
        rows = re.findall(r"^\s*[0-9.]+%\s+(\d+)\s+.*?\s+\[(.)\] ", text, re.M)
        if not rows or "# Total Lost Samples: 0\n" not in text:
            raise ValueError(f"{file}: missing or incomplete perf report")
        return sum(int(n) for n, scope in rows if scope == "k"), sum(int(n) for n, _ in rows)

    for name in ("prof-udp", "prof-xdp"):
        with tarfile.open(HERE / (name + ".tar.gz")) as archive:
            for workload in ("open", "close", "fixed"):
                base = f"{name}/{workload}/"
                log = archive.extractfile(base + "trial.log").read().decode()
                tx = counters(log.split("[sender]\n")[1].split("\n[")[0])
                start = tx["send_start_ns"]
                stop = start + tx["elapsed_ns"] + tx.get("tx_data_drain_ns", 0)
                window = archive.extractfile(base + "window.txt").read().decode().strip()
                expected = ",".join(f"{ns // 10**9}.{ns % 10**9:09d}" for ns in (start, stop))
                if not log.startswith("unscored_profile perf\n") or window != expected:
                    raise ValueError(f"{base}invalid profiling window")
                samples(base + "irq.txt")
                kernel, total = samples(base + "sender.txt")
                print(f"{base} kernel samples on TX thread: {kernel}/{total}")
    with tarfile.open(HERE / "irqprofile.tar.gz") as archive:
        for path in ("udp", "xdp"):
            for cpu in (6, 8):
                samples(f"irqprofile/{path}-{cpu}.txt")


if __name__ == "__main__":
    check_build("SHA256SUMS")
    check_build("TUNED-SHA256SUMS")
    for sender in ("udp", "xdp"):
        check(HERE, "probe-" + sender)
        check(HERE, "ingress-" + sender)
    check(HERE, "xdp-day", stopped_before_send="close-0-udp")
    check_tuned(check_pair())
    check_ports()
    check_tuning()
    check_profiles()
