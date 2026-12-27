"""Run as root on Linux with a build directory. Only use private veth devices."""

import json
import os
import select
import struct
import subprocess
import sys
from contextlib import ExitStack, contextmanager
from pathlib import Path

TX = f"tickring-test-tx-{os.getpid()}"
RX = f"tickring-test-rx-{os.getpid()}"
ADDRESS = "192.0.2.2"

# These peers run in separate network namespaces and use only ordinary UDP.
SEND = """
import socket, sys
with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as peer:
    for packet in sys.argv[3:]:
        peer.sendto(bytes.fromhex(packet), (sys.argv[1], int(sys.argv[2])))
"""
LISTEN = """
import socket, sys
with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as peer:
    peer.bind((sys.argv[1], 18001))
    peer.settimeout(3)
    print("ready", flush=True)
    assert peer.recv(100) == b"pass"
"""


def send(port, packets):
    subprocess.run(["ip", "netns", "exec", TX, sys.executable, "-c", SEND, ADDRESS,
                    str(port), *(p.hex() for p in packets)], check=True, timeout=4)


@contextmanager
def started(command, ready):
    with subprocess.Popen(command, stdout=subprocess.PIPE, text=True) as proc:
        try:
            assert select.select([proc.stdout], [], [], 5)[0], "startup timed out"
            assert proc.stdout.readline().strip() == ready, command
            yield proc
        finally:
            if proc.poll() is None:
                proc.kill()


def attached():
    link = subprocess.check_output(["ip", "-n", RX, "-j", "link", "show", "dev", "listen"])
    return json.loads(link)[0].get("xdp")


def check(binary, packets, *options, reject=False, **counters):
    cmd = ["ip", "netns", "exec", RX, binary, "listen", ADDRESS, "18000", "--expect", "3", *options]
    with started([*cmd, "--timeout-ms", "5000", "--latency"], "ready 18000") as proc:
        link = attached()
        assert link, "no XDP program at readiness"
        # Check the live link, independently of the requested mode in stdout.
        assert link["mode"] == (2 if "generic" in options else 1), link
        if not reject and not options:
            # A competing receiver must fail without replacing the live one.
            second = subprocess.run([*cmd, "--timeout-ms", "200"], capture_output=True,
                                    text=True, timeout=4)
            assert second.returncode > 0 and "ready " not in second.stdout, second
            with started(["ip", "netns", "exec", RX, sys.executable, "-c", LISTEN, ADDRESS],
                         "ready") as listener:
                send(18001, [b"pass"])
                assert listener.wait(timeout=4) == 0, "unrelated UDP did not pass"
        send(18000, packets)
        # readline() can already have buffered counters following "ready".
        proc.wait(timeout=7)
        out = proc.stdout.read()
    assert not attached(), "receiver left XDP attached"
    assert (proc.returncode > 0 if reject else proc.returncode == 0), out
    if reject:
        assert "p50_ns " not in out, out
    else:
        counters.update(xdp_mode="generic" if "generic" in options else "native",
                        xdp_action="pass" if "--udp" in options else "redirect",
                        xdp_matched=6, stamp_collisions=0, xdp_other_queue=0, redirect_errors=0)
        if "--udp" not in options:
            ring = int(options[options.index("--ring-size") + 1]) if "--ring-size" in options else 16384
            counters.update(bind_mode="copy", umem_bytes=(ring + 64) * 4096, rx_dropped=0, rx_invalid_descs=0,
                            rx_ring_full=0, rx_fill_ring_empty_descs=0, checksum_errors=0)
        counters.update(messages=3, data_packets=2, heartbeats=1, end_markers=3,
                        type_S=2, type_D=1, latency_samples=3, timestamp_errors=0,
                        gaps=0, missing=0, malformed=0, errors=0)
    for key, value in counters.items():
        assert f"{key} {value}" in out.splitlines(), (key, value, out)


def test(binary):
    header = struct.Struct("!10sQH")
    session = b"TICKRING01"
    first = (header.pack(session, 1, 2) + struct.pack("!Hc10xc", 12, b"S", b"O")
             + struct.pack("!Hc10xQ", 19, b"D", 42))
    heartbeat = header.pack(session, 3, 0)
    last = header.pack(session, 3, 1) + struct.pack("!Hc10xc", 12, b"S", b"C")
    end = header.pack(session, 4, 0xFFFF)
    complete = [first, heartbeat, last, end, end, end]
    check(binary, complete)
    check(binary, complete, "--udp")
    check(binary, complete, "--xdp-mode", "generic", "--wait", "block", "--ring-size", "64")
    # An impossible combination must not silently fall back to copy mode.
    invalid = subprocess.run(["ip", "netns", "exec", RX, binary, "listen", ADDRESS, "18000",
                              "--expect", "3", "--xdp-mode", "generic", "--bind", "zero-copy"],
                             capture_output=True, text=True, timeout=4)
    assert invalid.returncode > 0 and "ready " not in invalid.stdout and not attached()
    check(binary, [last, end], reject=True, gaps=1, missing=2)
    check(binary, [first[:-1], last, end], reject=True, malformed=1, missing=2)
    # The clock lookup still uses the original sequence (2) when only
    # sequence 3 in this overlapping packet should reach the decoder.
    overlap = header.pack(session, 2, 2) + first[-21:] + last[20:]
    check(binary, [first, overlap, end], reject=True, duplicates=1, messages=3,
          undelivered=0, missing=0, type_S=2, type_D=1, timestamp_errors=0, latency_samples=3)
    # The malformed datagram has a readable sequence, but never gets as
    # far as begin_packet(). Reusing its occupied slot must fail the run
    # even though the subsequent valid packets cover the whole session.
    for options in ((), ("--udp",)):
        check(binary, [first[:-1], first, last, end], *options, reject=True,
              stamp_collisions=1, malformed=1, messages=3, missing=0)
    foreign = header.pack(b"NASDAQ0001", 1, 0)
    check(binary, [foreign, first, last, end], reject=True, errors=1, missing=0)


if __name__ == "__main__":
    if len(sys.argv) != 2 or os.geteuid() != 0:
        sys.exit("usage: sudo python3 tests/xdp_test.py BUILD_DIR")
    with ExitStack() as cleanup:
        for namespace in (TX, RX):
            subprocess.run(["ip", "netns", "add", namespace], check=True)
            cleanup.callback(subprocess.run, ["ip", "netns", "del", namespace], check=True)
        subprocess.run(["ip", "-n", TX, "link", "add", "feed", "type", "veth", "peer",
                        "name", "listen", "netns", RX], check=True)
        for namespace, device, ip in [(TX, "feed", "192.0.2.1"), (RX, "listen", ADDRESS)]:
            subprocess.run(["ip", "-n", namespace, "addr", "add", ip + "/30", "dev", device],
                           check=True)
            subprocess.run(["ip", "-n", namespace, "link", "set", device, "up"], check=True)
        # Deliver complete wire checksums, without veth partial offload metadata.
        subprocess.run(["ip", "netns", "exec", TX, "ethtool", "-K", "feed", "tx", "off"], check=True)
        test(Path(sys.argv[1]).resolve() / "xdp-recv")
