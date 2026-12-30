"""Run TickRing over an already configured private link, with the coordinator on RX."""
import gzip
import ipaddress
import json
import os
import re
import secrets
import shlex
import subprocess
import tempfile
import time
from contextlib import ExitStack, contextmanager
from pathlib import Path

PROBE = Path(__file__).with_name("inspect_link.py")
PORT = 18000
PRIVATE = [ipaddress.ip_network(cidr) for cidr in ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16", "192.0.2.0/24")]


def fixed_coalescing(report):
    """Only restore explicit, fixed timers. Adaptive and unsupported modes are ambiguous."""
    if not report or not re.search(r"^Adaptive RX:\s+off\s+TX:\s+off\s*$", report, re.M):
        raise ValueError("disable adaptive RX and TX before requesting coalescing restoration")
    timers = []
    for name in ("rx-usecs", "tx-usecs"):
        match = re.search(rf"^{name}:\s+(\d+)\s*$", report, re.M)
        if not match:
            raise ValueError(f"missing fixed {name}")
        timers.append(int(match[1]))
    return tuple(timers)


def endpoint(cmd, namespace=None, ssh=None):
    argv = [str(s) for s in cmd]
    if namespace:
        argv = ["ip", "netns", "exec", namespace, *argv]
    argv = ["sudo", "-n", *argv]
    if ssh:
        return ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", "--", ssh, shlex.join(argv)]
    return argv


def wait_marker(proc, output, marker, timeout):
    end = time.monotonic() + timeout
    while proc.poll() is None:
        if os.pread(output.fileno(), len(marker), 0) == marker:
            return
        if time.monotonic() >= end:
            raise TimeoutError(f"timed out waiting for {marker.strip()!r}")
        time.sleep(0.01)
    raise OSError(f"endpoint exited before {marker.strip()!r}")


@contextmanager
def running(cmd, **kwargs):
    # Popen.__exit__ waits for the child, even after a timeout. Stop the
    # endpoint first. Each host also wraps the command with timeout(1).
    with subprocess.Popen(cmd, **kwargs) as proc:
        try:
            yield proc
        finally:
            if proc.poll() is None:
                try:
                    proc.terminate()
                except PermissionError:
                    pass  # sudo may require the host's own timeout


def run_pair(rx, tx, checksum, mode, timeout, ready=None):
    # Prepare the replay first. Closing stdin before 'go' cancels dispatch.
    # Capture to files so a large histogram can never block the receiver.
    status, failure = 1, ""
    with tempfile.TemporaryFile(mode="w+") as errors, tempfile.TemporaryFile(mode="w+") as out, \
            tempfile.TemporaryFile(mode="w+") as sent:
        try:
            with running(tx, stdin=subprocess.PIPE, stdout=sent, stderr=errors) as sender:
                wait_marker(sender, sent, b"prepared\n", 120)
                with running(rx, stdout=out, stderr=errors) as proc:
                    wait_marker(proc, out, f"ready {PORT}\n".encode(), 60)
                    if ready:
                        ready()
                    if proc.poll() is not None:
                        raise OSError("receiver exited during link checks")
                    sender.communicate(input=b"go\n", timeout=timeout)
                    # Keep both logs even on failure. The receiver has its own idle timeout.
                    rx_status = proc.wait(timeout=120)
                    status = sender.returncode or rx_status
        except (OSError, subprocess.SubprocessError) as exc:
            failure = f"{exc}\n"
        errors.seek(0)
        sent.seek(0)
        out.seek(0)
        report = f"tx_checksum {checksum}\n[sender]\n{sent.read()}[{mode}]\n{out.read()}"
        return subprocess.CompletedProcess({"tx": tx, "rx": rx}, status, report, errors.read() + failure)


class Link:
    def __init__(self, args):
        self.args = args
        cfg = json.loads(args.link.read_text())
        tx, rx = cfg["tx"], cfg["rx"]
        self.tx_device, self.rx_device = tx["device"], rx["device"]
        self.src, self.dst = tx["ip"], rx["ip"]
        self.ssh = tx.get("ssh")
        self.tx_ns, self.rx_ns = tx.get("netns"), rx.get("netns")
        # tx.bind opts into AF_XDP independently of the top-level RX bind.
        self.tx_bind = tx.get("bind")
        self.tx_queue = tx.get("queue", 0)
        if "bind" in tx and self.tx_bind not in ("copy", "zero-copy"):
            raise ValueError("tx.bind must be copy or zero-copy")
        if "queue" in tx and (not self.tx_bind or type(self.tx_queue) is not int or
                              not 0 <= self.tx_queue <= 65535):
            raise ValueError("tx.queue requires tx.bind and an integer in 0..65535")
        self.sender = "xdp-replay" if self.tx_bind else "itch-replay"
        self.restore_coalescing = []
        self.coalescing = {}
        for side, config in (("tx", tx), ("rx", rx)):
            enabled = config.get("restore_coalescing", False)
            if type(enabled) is not bool:
                raise ValueError(f"{side}.restore_coalescing must be a boolean")
            if enabled:
                self.restore_coalescing.append(side)
        self.build, self.day = Path(tx.get("build", args.build)), Path(tx.get("day", args.day))
        self.queue, self.bind = cfg.get("queue", 0), cfg.get("bind", "copy")
        self.rx_wakeup = rx.get("wakeup", "explicit")
        if (self.rx_wakeup not in ("explicit", "implicit") or
                (self.rx_wakeup == "implicit" and self.bind != "zero-copy")):
            raise ValueError("rx.wakeup must be explicit, or implicit with zero-copy RX")
        self.source_port = cfg.get("source_port", 18001)
        if self.src == self.dst or not any(all(ipaddress.IPv4Address(ip) in net for ip in (self.src, self.dst))
                                              for net in PRIVATE):
            raise ValueError("choose two distinct addresses on a private data link")
        if self.ssh:
            if not re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9_.-]*", self.ssh):
                raise ValueError("tx.ssh must be an SSH host alias")
            if not self.build.is_absolute() or not self.day.is_absolute():
                raise ValueError("use absolute sender paths for SSH")
        elif self.tx_ns == self.rx_ns or args.tx_cpu == args.rx_cpu:
            raise ValueError("single-host trials require separate network namespaces and CPUs")
        if self.bind not in ("copy", "zero-copy") or not 1024 <= self.source_port <= 65535:
            raise ValueError("invalid bind mode or source port")

    def tx(self, *cmd):
        return endpoint(cmd, self.tx_ns, self.ssh)

    def rx(self, *cmd):
        return endpoint(cmd, self.rx_ns)

    def inspect(self, ready=False):
        hosts = {}
        for name, command, dev, ip, peer, cpu in [
                ("tx", self.tx, self.tx_device, self.src, self.dst, self.args.tx_cpu),
                ("rx", self.rx, self.rx_device, self.dst, self.src, self.args.rx_cpu)]:
            extra = ["--lab"] if self.args.lab else []
            if ready:
                extra.append("--ready")
            cmd = command("python3", "-", dev, ip, peer, cpu, *extra)
            proc = subprocess.run(cmd, text=True, input=PROBE.read_text(), timeout=15 if ready else 30,
                                  capture_output=True)
            if proc.returncode:
                raise OSError(f"{name} link check failed: {proc.stderr.strip()}")
            if not ready:
                hosts[name] = json.loads(proc.stdout)
        if ready:
            return
        if self.queue not in hosts["rx"]["rx_queues"]:
            raise ValueError("requested RX queue does not exist")
        if self.tx_bind:
            queue = f"/sys/class/net/{self.tx_device}/queues/tx-{self.tx_queue}"
            if subprocess.run(self.tx("test", "-d", queue), timeout=15).returncode:
                raise ValueError("requested TX queue does not exist")
        for side in self.restore_coalescing:
            report = hosts[side]["ethtool"]["-c"]
            fixed_coalescing(report)
            if side in self.coalescing and report != self.coalescing[side]:
                raise ValueError(f"{side} coalescing changed between inspections")
            self.coalescing[side] = report
        # The frame builder computes both checksums regardless of NIC features.
        self.checksum = "software" if self.tx_bind else hosts["tx"]["tx_checksum"]
        mtu = min(h["mtu"] for h in hosts.values())
        self.payload = 1472 if mtu >= 1500 else 1422
        return hosts

    def ensure_coalescing(self, side="rx"):
        # i40e can reset timers on both XDP attach and detach. Use the
        # initial validated NIC settings, never values supplied by a trial.
        baseline = self.coalescing[side]
        rx, tx = fixed_coalescing(baseline)
        command, device = (self.tx, self.tx_device) if side == "tx" else (self.rx, self.rx_device)
        query = command("env", "LC_ALL=C", "ethtool", "-c", device)
        current = subprocess.check_output(query, text=True, timeout=5).strip()
        if current != baseline:
            subprocess.run(command("ethtool", "-C", device, "adaptive-rx", "off",
                                   "adaptive-tx", "off", "rx-usecs", rx, "tx-usecs", tx),
                           check=True, timeout=5)
            current = subprocess.check_output(query, text=True, timeout=5).strip()
            if current != baseline:
                raise OSError(f"could not restore initial {side} coalescing")
        return current

    def hashes(self):
        files = {self.sender: self.build / self.sender, "day": self.day}
        if self.tx_bind == "zero-copy":
            files["pass.bpf.o"] = self.build / "pass.bpf.o"
        output = subprocess.check_output(self.tx("sha256sum", "--", *files.values()),
                                         text=True, timeout=300)
        return dict(zip(files, (line.split()[0] for line in output.splitlines()), strict=True))

    def snapshot(self, name):
        # Cumulative driver counters are diagnostic. Some NICs account redirected packets differently.
        for side, command, dev in [("rx", self.rx, self.rx_device), ("tx", self.tx, self.tx_device)]:
            with (self.args.output / f"{side}-{name}.txt").open("w") as f:
                subprocess.run(command("ethtool", "-S", dev), stdout=f, stderr=f, timeout=30)

    def trial_snapshot(self, name):
        # Keep only interrupts belonging to the data NIC. Record both hosts
        # outside the replay window, including unsuccessful and warm-up runs.
        if self.args.lab:
            return
        script = """
            date -u +%FT%T.%NZ
            ethtool -S "$1"
            tc -s qdisc show dev "$1"
            awk 'BEGIN { for (i=1; i<ARGC; i++) {
                    sub(/^.*\\//, "", ARGV[i]); irq[ARGV[i] ":"]=1; delete ARGV[i]
                 } }
                 NR == 1 || $1 in irq' /sys/class/net/"$1"/device/msi_irqs/* < /proc/interrupts
        """
        for side, call, dev in [("rx", self.rx, self.rx_device), ("tx", self.tx, self.tx_device)]:
            data = subprocess.check_output(call("sh", "-ec", script, "counters", dev), timeout=30)
            with gzip.open(self.args.output / f"{name}-{side}.txt.gz", "wb") as f:
                f.write(data)

    def run(self, case, path, offset, *, tx_prefix=()):
        args = self.args
        session = secrets.token_hex(5)
        udp = path == "udp"
        if udp and not case.latency:
            rx = [args.build / "udp-recv", self.dst, PORT, "--device", self.rx_device]
        else:
            rx = [args.build / "xdp-recv", self.rx_device, self.dst, PORT,
                  "--queue", self.queue, "--xdp-mode", "native"]
            rx += ["--udp"] if udp else ["--bind", self.bind, "--ring-size", args.ring_size]
            if not udp and self.rx_wakeup == "implicit":
                rx.append("--implicit-wakeup")
        if udp:
            rx += ["--rcvbuf", args.rcvbuf]
        if case.ingress:
            rx += ["--arrival-bins", case.rate or "exchange"]
        elif case.latency:
            rx += ["--latency"]
        if case.mode == "verify":
            rx += ["--verify", args.day]
        rx += ["--session", session, "--wait", args.wait, "--batch", args.batch, "--expect", case.count]
        pacing = ["--rate", case.rate] if case.rate else ["--speed", 1]
        tx = [self.build / self.sender, self.day, self.dst, PORT, "--device", self.tx_device,
              "--interface", self.src, "--source-port", self.source_port, "--payload", self.payload,
              "--wait-start", "--session", session, "--offset", offset, "--limit", case.count, *pacing]
        if self.tx_bind:
            # Raw frames need a resolved neighbour before the sender can prepare.
            # Also recheck both ports after attachment, immediately before 'go'.
            self.inspect(ready=True)
            tx += ["--bind", self.tx_bind, "--queue", self.tx_queue]
        timeout = 120 + (case.count // case.rate if case.rate else 2)
        sender = self.tx("timeout", timeout + 240, *tx_prefix, "taskset", "-c", args.tx_cpu, *tx)
        receiver = self.rx("timeout", timeout + 120, "taskset", "-c", args.rx_cpu, *rx)
        settings = {}

        def ready():
            self.inspect(ready=True)
            for side in self.restore_coalescing:
                settings[f"{side}_coalescing_before_dispatch"] = self.ensure_coalescing(side)

        with ExitStack() as restore:
            for side in self.restore_coalescing:
                restore.callback(self.ensure_coalescing, side)
            result = run_pair(receiver, sender, self.checksum, case.mode, timeout + 15, ready=ready)
        result.args.update(settings)
        return result
