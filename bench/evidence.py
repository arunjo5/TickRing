"""Recheck physical-link runs from data files only. Never execute archived commands."""
import gzip
import json
import tarfile
from types import SimpleNamespace

import compare as bench


def workloads(a):
    cases = [bench.Workload(k, bench.SLICES[k][2], ingress=a.ingress) if k in bench.SLICES
             else bench.Workload(k, a.limit, a.latency_rate, a.ingress) for k in a.latency]
    if a.ingress:
        return [], cases, [(c, n, "udp") for c in cases for n in range(a.rounds + 1)]

    checks = [bench.Workload("probe", 100_000, 500_000)]
    if a.probe:
        cases = []
    else:
        checks.append(bench.Workload("verify", bench.DAY_COUNT, a.verify_rate))
        cases.extend(bench.Workload(f"rate-{r}", a.limit, r) for r in a.rates)
    schedule = [(check, 0, path) for check in checks for path in bench.PATHS]
    schedule.extend(bench.schedule(cases, a.rounds))
    return checks, cases, schedule


def settings(m, cfg):
    tx, rx = cfg["tx"], cfg["rx"]
    hosts = m["endpoints"]
    bind = tx.get("bind")
    binary = "xdp-replay" if bind else "itch-replay"
    checksum = "software" if bind else hosts["tx"]["tx_checksum"]
    payload = 1472 if min(h["mtu"] for h in hosts.values()) >= 1500 else 1422
    # The original Dallas results predate AF_XDP transmission.
    sender = m.get("sender", {"backend": "udp", "binary": "itch-replay"})
    if not (m["platform"] == "physical link" and not m["args"]["lab"]
            and m["day_sha256"] == m["tx_sha256"]["day"] == bench.DAY_SHA256
            and m["sha256"][binary] == m["tx_sha256"][binary]
            and m["tx_checksum"] == checksum and m["payload"] == payload
            and sender["binary"] == binary and sender.get("bind") == bind
            and sender["backend"] == ("af_xdp" if bind else "udp")
            and sender.get("queue", 0) == tx.get("queue", 0)
            and (bind != "zero-copy" or "pass.bpf.o" in m["tx_sha256"])):
        raise ValueError("input, sender or platform mismatch")
    for side in ("tx", "rx"):
        h = hosts[side]
        if (h["device"] != cfg[side]["device"] or h["cpu_id"] != m["args"][side + "_cpu"]
                or h["virtualization"] != "none"):
            raise ValueError(f"{side} endpoint mismatch")
    if m.get("rx_wakeup", "explicit") != rx.get("wakeup", "explicit"):
        raise ValueError("RX wakeup setting changed")
    return SimpleNamespace(tx_device=tx["device"], rx_device=rx["device"], source_port=cfg["source_port"],
                           rx_wakeup=m.get("rx_wakeup"),
                           bind=cfg["bind"], queue=cfg["queue"], checksum=checksum, payload=payload,
                           tx_bind=bind, tx_queue=tx.get("queue", 0))


def check(directory, name, *, stopped_before_send=None):
    with tarfile.open(directory / f"{name}.tar.gz") as archive:
        def read(file):
            member = archive.getmember(f"{name}/{file}")
            if not member.isfile():
                raise ValueError(f"{name}/{file}: missing regular file")
            return archive.extractfile(member).read()

        m = json.loads(read("manifest.json"))
        cfg = json.loads(read("link.json"))
        link = settings(m, cfg)
        args = SimpleNamespace(**{"ingress": False, **m["args"]})
        checks, cases, schedule = workloads(args)
        if stopped_before_send:
            labels = [f"{c.name}-{n}-{path}" for c, n, path in schedule]
            schedule = schedule[:labels.index(stopped_before_send) + 1]
        rows = []
        for (case, trial, path), line in zip(schedule, read("trials.jsonl").splitlines(), strict=True):
            recorded = json.loads(line)
            label = f"{case.name}-{trial}-{path}"
            text = read(label + ".log").decode()
            result = bench.assess(text, recorded["exit"], case, path, not trial, args, link)
            result.update(workload=case.name, trial=trial, path=path, physical=True)
            if any(recorded[k] != v for k, v in result.items()):
                raise ValueError(f"{name}/{label}: inconsistent counters or trial order")
            if label == stopped_before_send and (not result["exit"] or "send_start_ns " in text
                                                 or not read(label + ".err")):
                raise ValueError(f"{name}/{label}: expected a pre-dispatch failure")
            for side in ("tx", "rx"):
                if label != stopped_before_send and cfg[side].get("restore_coalescing"):
                    report = recorded["command"][f"{side}_coalescing_before_dispatch"]
                    if report != m["endpoints"][side]["ethtool"]["-c"]:
                        raise ValueError(f"{name}/{label}: {side} moderation changed")
                for when in ("before", "after"):
                    if not gzip.decompress(read(f"{label}-{when}-{side}.txt.gz")):
                        raise ValueError(f"{name}/{label}: empty NIC snapshot")
            if case in checks:
                if result["issues"]:
                    raise ValueError(f"{name}/{label}: failed prerequisite")
            else:
                rows.append(result)
        summary_path = directory / f"{name}.json"
        if args.probe or args.ingress or stopped_before_send:
            if f"{name}/summary.json" in archive.getnames() or summary_path.exists():
                raise ValueError(f"{name}: unexpected score on a diagnostic")
        else:
            summary = json.loads(read("summary.json"))
            scores = json.loads(json.dumps(bench.score_report(args, cases, rows, m)))
            if summary != json.loads(summary_path.read_text()) or summary != scores:
                raise ValueError(f"{name}: summary mismatch")
        print(f"{name}: {len(schedule)} logs checked, including {sum(bool(r['issues']) for r in rows)} with issues")
        return m
