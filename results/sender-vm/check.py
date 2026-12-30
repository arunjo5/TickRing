"""Reconcile saved development runs without networking or market data."""
import json
import sys
import tarfile
from pathlib import Path
from types import SimpleNamespace

HERE = Path(__file__).resolve().parent
sys.dont_write_bytecode = True
sys.path.insert(0, str(HERE.parents[1] / "bench"))
from compare import DAY_BYTES, DAY_COUNT, DAY_PACKETS, DAY_SHA256, Workload, assess, counters
from ingress import check_ingress


def check(name, text, row):
    def require(ok):
        if not ok:
            raise ValueError(f"inconsistent evidence in {name}")

    tx, rest = text.split("[sender]\n")[1].split("\n[", 1)
    mode, rx = rest.split("]\n", 1)
    sent, received = counters(tx), counters(rx)
    count, packets = sent["messages"], sent["data_packets"]
    require(not row["exit"] and packets == row["packets"] and sent["end_markers"] == 3)
    require(all(sent[k] == received[k] for k in ("messages", "data_packets", "heartbeats", "end_markers")))
    require(not any(received[k] for k in ("missing", "duplicates", "gaps", "undelivered", "late", "errors", "malformed")))
    require(received["end_of_session"] and count == sum(n for k, n in received.items() if k.startswith("type_")))
    require(sent["sender_late_over_100us"] == row["late_packets"])
    if count == DAY_COUNT:
        require(packets == DAY_PACKETS[1472] and sent["input_bytes"] == DAY_BYTES)
    if mode == "verify":
        require(received["matched_prefix_bytes"] == DAY_BYTES and received["reference_messages"] == count == DAY_COUNT)
    if mode == "ingress":
        require(all(row[k] == n for k, n in check_ingress(rx, received, packets).items()))
    if sent.get("tx_backend") == "af_xdp":
        require(sent["tx_bind_mode"] == "copy" and not sent["tx_invalid_descs"] and not sent["tx_outstanding"])
        require(sent["tx_submitted"] == sent["tx_completed"] == packets + sent["heartbeats"] + 3)
    if name.startswith("final-check/"):
        rate = {"verify": 10_000_000, "probe": 500_000, "paced": 5_000_000}.get(row["workload"], 18_000_000)
        case = Workload(row["workload"], count, rate)
        link = SimpleNamespace(checksum="software", tx_bind="copy", tx_queue=0, bind="copy", queue=0,
                               source_port=18001, tx_device="feed", rx_device="listen", payload=1472)
        replayed = assess(text, 0, case, row["path"], not row["trial"], link=link)
        require(replayed["issues"] == row["issues"] and sent["tx_completion_lateness_samples"] == packets)


with tarfile.open(HERE / "runs.tar.gz") as archive:
    def read(name):
        return archive.extractfile(name).read().decode()

    total = rejected = 0
    logs = {n for n in archive.getnames() if n.endswith(".log")}
    for folder in sorted({n.split("/")[0] for n in logs}):
        if json.loads(read(folder + "/manifest.json"))["day_sha256"] != DAY_SHA256:
            sys.exit("wrong input digest")
        for line in read(folder + "/trials.jsonl").splitlines():
            row = json.loads(line)
            if "trial" in row:
                repeat, path = row["trial"], row["path"]
            else:
                repeat, path = row["repeat"], "udp" if row["sender"] == "itch-replay" else "xdp"
            name = f"{folder}/{row['workload']}-{repeat}-{path}.log"
            logs.remove(name)
            check(name, read(name), row)
            total += 1
            rejected += bool(row["issues"])
    if logs or not total:
        sys.exit("incomplete trial index")
    print(f"Checked {total} VM logs, including {rejected} with recorded issues.")
