#!/usr/bin/env python3
"""Recompute the Dallas scores from archived logs without privileges or a NIC."""
import json
from pathlib import Path
import sys
import tarfile
from types import SimpleNamespace

HERE = Path(__file__).resolve().parent
sys.dont_write_bytecode = True
sys.path.insert(0, str(HERE.parents[1] / "bench"))
import compare as bench


def check(name):
    with tarfile.open(HERE / f"{name}.tar.gz") as archive:
        def read(file):
            return archive.extractfile(f"{name}/{file}").read().decode()

        manifest = json.loads(read("manifest.json"))
        args = SimpleNamespace(**manifest["args"])
        config = json.loads(read("link.json"))
        link = SimpleNamespace(tx_device=config["tx"]["device"], rx_device=config["rx"]["device"],
                               source_port=config["source_port"], bind=config["bind"], queue=config["queue"],
                               checksum=manifest["tx_checksum"], payload=manifest["payload"])
        if not (manifest["day_sha256"] == manifest["tx_sha256"]["day"] == bench.DAY_SHA256
                and manifest["sha256"]["itch-replay"] == manifest["tx_sha256"]["itch-replay"]):
            raise ValueError(f"{name}: input or sender hash mismatch")
        checks = [bench.Workload("probe", 100_000, 500_000),
                  bench.Workload("verify", bench.DAY_COUNT, args.verify_rate)]
        cases = [bench.Workload(k, bench.SLICES[k][2]) if k in bench.SLICES
                 else bench.Workload(k, args.limit, args.latency_rate) for k in args.latency]
        cases.extend(bench.Workload(f"rate-{r}", args.limit, r) for r in args.rates)
        schedule = [(case, 0, path) for case in checks for path in bench.PATHS]
        schedule.extend(bench.schedule(cases, args.rounds))
        rows = []
        for (case, trial, path), line in zip(schedule, read("trials.jsonl").splitlines(), strict=True):
            recorded = json.loads(line)
            label = f"{case.name}-{trial}-{path}"
            result = bench.assess(read(label + ".log"), recorded["exit"], case, path, not trial, args, link)
            result.update(workload=case.name, trial=trial, path=path, physical=True)
            if any(recorded[k] != v for k, v in result.items()):
                raise ValueError(f"{name}/{label}: inconsistent counters or trial order")
            if recorded["command"]["rx_coalescing_before_dispatch"] != manifest["endpoints"]["rx"]["ethtool"]["-c"]:
                raise ValueError(f"{name}/{label}: moderation changed")
            if case in checks:
                if result["issues"]:
                    raise ValueError(f"{name}/{label}: failed prerequisite")
            else:
                rows.append(result)
        summary = json.loads(read("summary.json"))
        scores = json.loads(json.dumps(bench.summarize(cases, rows, args.rounds)))
        if summary != json.loads((HERE / f"{name}.json").read_text()) or any(
                summary[k] != v for k, v in scores.items()):
            raise ValueError(f"{name}: summary mismatch")
        print(f"{name}: {len(schedule)} logs checked, including rejected points")


if __name__ == "__main__":
    for sweep in ("paired", "refined", "fixed"):
        check(sweep)
