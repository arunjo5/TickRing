#!/usr/bin/env python3
"""Read-only Linux endpoint checks. Also runs via python3 - on the replay host."""
import argparse
import ipaddress
import json
import os
import platform
import re
import subprocess
import time
from pathlib import Path

NET = Path("/sys/class/net")


def run(*cmd, optional=False):
    result = subprocess.run(cmd, env={**os.environ, "LC_ALL": "C"}, text=True,
                            capture_output=True, timeout=10)
    if result.returncode:
        if cmd == ("systemd-detect-virt",) and result.returncode == 1 and result.stdout.strip() == "none":
            return "none"
        if optional:
            return None
        raise SystemExit(f"{' '.join(cmd)} failed: {result.stderr.strip()}")
    return result.stdout.strip()


def ip(*args):
    return json.loads(run("ip", "-j", *args))


def fields(text):
    return {k.strip(): v.strip() for k, sep, v in (line.partition(":") for line in text.splitlines()) if sep}


def number(path):
    try:
        return int(path.read_text())
    except (OSError, ValueError):
        return None


def ready(device, peer):
    # XDP attachment may reset the NIC after the initial inspection.
    # A permanent ARP mapping survives a dead peer. Require an actual
    # reply in that case. Dynamic resolution can work with ICMP blocked.
    deadline = time.monotonic() + 8
    stable = 0
    while time.monotonic() < deadline:
        stable = stable + 1 if number(NET / device / "carrier") == 1 else 0
        if stable >= 4:
            reply = run("ping", "-I", device, "-c", "1", "-W", "1", "-n", str(peer), optional=True)
            rows = ip("-4", "neigh", "show", "to", str(peer), "dev", device)
            states = {"REACHABLE"} if reply is None else {"REACHABLE", "PERMANENT"}
            if (any("lladdr" in r and states.intersection(r["state"]) for r in rows)
                    and number(NET / device / "carrier") == 1):
                return
        time.sleep(0.1)
    raise SystemExit(f"{device}: need stable carrier and a reachable peer after XDP setup "
                     "(permanent neighbors must answer ping)")


def tuning(nic, cpu):
    def value(path):
        try:
            return path.read_text().strip()
        except OSError:
            return None

    irqs = nic / "device/msi_irqs"
    return dict(governor=value(Path(f"/sys/devices/system/cpu/cpu{cpu}/cpufreq/scaling_governor")),
                irq_cpus={i.name: value(Path("/proc/irq") / i.name / "effective_affinity_list")
                          for i in irqs.glob("*")},
                rps_cpus={q.name: value(q / "rps_cpus") for q in (nic / "queues").glob("rx-*")})


def inspect(device, ipv4, peer_ipv4, cpu, lab):
    if not re.fullmatch(r"[a-zA-Z0-9_][a-zA-Z0-9_.-]{0,14}", device):
        raise SystemExit("invalid device name")
    if cpu not in os.sched_getaffinity(0):
        raise SystemExit(f"CPU {cpu} unavailable")
    if ipv4 == peer_ipv4 or any(a.is_multicast or a.is_unspecified or a.is_loopback for a in (ipv4, peer_ipv4)):
        raise SystemExit("expected two distinct unicast addresses")

    nic = NET / device
    link, = ip("-d", "link", "show", "dev", device)
    if link["link_type"] != "ether" or not {"UP", "LOWER_UP"} <= set(link["flags"]) or link["mtu"] < 1450:
        raise SystemExit("need an active Ethernet link with MTU >= 1450")
    if "xdp" in link or "master" in link or any(nic.glob("upper_*")):
        raise SystemExit("device already has XDP, a master or an upper interface")
    virt = run("systemd-detect-virt")
    pci = nic / "device"
    if not lab and (virt != "none" or link.get("linkinfo", {}).get("info_kind") or
                    (pci / "subsystem").resolve().name != "pci" or (pci / "physfn").exists()):
        raise SystemExit("need a dedicated physical PCI NIC on bare metal")

    addresses, = ip("-4", "address", "show", "dev", device)
    if not any(a["local"] == str(ipv4) for a in addresses["addr_info"]):
        raise SystemExit("IPv4 address does not belong to device")
    for family in ("-4", "-6"):
        for route in ip(family, "route", "show", "table", "all", "default"):
            if any(hop.get("dev") == device for hop in [route, *route.get("nexthops", [])]):
                raise SystemExit("device carries a default route")
    route, = ip("-4", "route", "get", str(peer_ipv4), "from", str(ipv4))
    if (route.get("dev") != device or route.get("type", "unicast") != "unicast" or
            {"gateway", "via", "encap"} & route.keys()):
        raise SystemExit("peer must be directly on-link through the selected device")

    queues = sorted(int(q.name[3:]) for q in (nic / "queues").glob("rx-*"))
    if not queues:
        raise SystemExit("no RX queues found")
    # Capture tuning state only. Omit address, neighbour and full route dumps.
    settings = {}
    for flag in ("-i", "-k", "-c", "-T", "-g", "-l", "-a"):
        raw = run("ethtool", flag, device, optional=flag not in ("-i", "-k"))
        settings[flag] = re.sub(r"(?i)(?:[0-9a-f]{2}:){5}[0-9a-f]{2}", "[redacted]", raw) if raw else None
    driver = fields(settings["-i"] or "")["driver"]
    features = fields(settings["-k"] or "")
    # The aggregate tx-checksumming flag can also cover just IPv6 or SCTP.
    keys = ("tx-checksum-ip-generic", "tx-checksum-ipv4")
    if not any(k in features for k in keys) and not features.get("tx-checksumming", "").startswith("off"):
        raise SystemExit("could not determine IPv4 TX checksum mode")
    offload = any(features.get(key, "").startswith("on") for key in keys)
    speed = number(nic / "speed")
    pci_id = None
    if (pci / "subsystem").resolve().name == "pci":
        pci_id = ":".join((pci / field).read_text().strip().removeprefix("0x")
                          for field in ("vendor", "device"))
    info = fields(run("lscpu"))
    model = info.get("Model name")
    if not model or model == "-":
        model = f"{info.get('Vendor ID', '')} {platform.machine()}".strip()
    return dict(device=device, mtu=link["mtu"], driver=driver, speed_mbps=speed if speed and speed > 0 else None,
                kernel=platform.release(), cpu=model, cpu_id=cpu, virtualization=virt,
                pci_id=pci_id, rx_queues=queues, numa_node=number(pci / "numa_node"), tuning=tuning(nic, cpu),
                tx_checksum="offload" if offload else "software", ethtool=settings)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("device")
    parser.add_argument("ipv4", type=ipaddress.IPv4Address)
    parser.add_argument("peer_ipv4", type=ipaddress.IPv4Address)
    parser.add_argument("cpu", type=int)
    parser.add_argument("--lab", action="store_true")
    parser.add_argument("--ready", action="store_true")
    try:
        args = vars(parser.parse_args())
        if args.pop("ready"):
            ready(args["device"], args["peer_ipv4"])
        else:
            print(json.dumps(inspect(**args)))
    except (OSError, ValueError, KeyError, subprocess.TimeoutExpired) as exc:
        raise SystemExit(f"link inspection failed: {exc}") from exc
