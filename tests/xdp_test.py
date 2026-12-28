"""Run as root on Linux with a build directory. Only use private veth devices."""

import json
import os
import select
import struct
import subprocess
import sys
import tempfile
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
    with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as proc:
        try:
            assert select.select([proc.stdout], [], [], 5)[0], "startup timed out"
            line = proc.stdout.readline().strip()
            assert line == ready, (command, line)
            yield proc
        finally:
            if proc.poll() is None:
                proc.kill()


def attached():
    link = subprocess.check_output(["ip", "-n", RX, "-j", "link", "show", "dev", "listen"])
    return json.loads(link)[0].get("xdp")


def check(binary, packets, *options, expected=3, timeout_ms=5000, reject=False, **counters):
    xdp = binary.name == "xdp-recv"
    cmd = ["ip", "netns", "exec", RX, binary]
    if xdp:
        cmd.append("listen")
    cmd.extend([ADDRESS, "18000", "--expect", str(expected), *options])
    mode = [] if "--verify" in options else ["--latency"]
    with started([*cmd, "--timeout-ms", str(timeout_ms), *mode], "ready 18000") as proc:
        link = attached()
        assert bool(link) == xdp, (cmd, link)
        if xdp:
            # Check the live link, independently of the requested mode in stdout.
            assert link["mode"] == (2 if "generic" in options else 1), link
        if xdp and not reject and not options:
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
    assert proc.returncode == int(reject), (cmd, proc.returncode, out)
    if reject:
        assert not any(label in out for label in ("p50_ns ", "p99_ns ", "p999_ns ", "last_decode_batch_ns ")), out
    if xdp:
        counters.update(xdp_mode="generic" if "generic" in options else "native",
                        xdp_action="pass" if "--udp" in options else "redirect",
                        xdp_matched=len(packets), xdp_other_queue=0, redirect_errors=0)
        counters.setdefault("stamp_collisions", 0)
        if "--udp" not in options:
            ring = int(options[options.index("--ring-size") + 1]) if "--ring-size" in options else 16384
            counters.update(bind_mode="copy", umem_bytes=(ring + 64) * 4096, rx_dropped=0, rx_invalid_descs=0,
                            rx_ring_full=0, rx_fill_ring_empty_descs=0, checksum_errors=0)
    else:
        counters.update(socket_drops=0, truncated=0, control_truncated=0)
    for key, value in counters.items():
        assert f"{key} {value}" in out.splitlines(), (cmd, key, value, out)


def test_faults(build, reference):
    # Exercise all five layouts absent from the sample day. Each record has
    # a distinct tracking number and six-byte timestamp. The sender below
    # never calls TickRing's packetizer or decoder.
    def record(sequence, kind, body):
        stamp = (34_200_000_000_000 + sequence).to_bytes(6, "big")
        return struct.pack("!HcHH6s", 11 + len(body), kind, int(kind != b"W"), sequence, stamp) + body

    records = [
        record(1, b"W", b"2"),
        record(2, b"h", b"TEST    QH"),
        record(3, b"N", b"TEST    A"),
        record(4, b"B", struct.pack("!Q", 0xFEDCBA9876543210)),
        record(5, b"O", b"TEST    Y" + struct.pack("!IIIQII", 10000, 30000, 20000,
                                                  34_200_000_000_004, 15000, 25000)),
    ]
    reference.write_bytes(b"".join(records))
    header = struct.Struct("!10sQH")
    first = header.pack(b"TICKRING01", 1, 2) + records[0] + records[1]
    middle = header.pack(b"TICKRING01", 3, 2) + records[2] + records[3]
    last = header.pack(b"TICKRING01", 5, 1) + records[4]
    end = header.pack(b"TICKRING01", 6, 0xFFFF)
    reordered = [first, last, middle, end]

    for binary in (build / "udp-recv", build / "xdp-recv"):
        def verify(packets, matched, *, reject=True, **overrides):
            counters = dict(gaps=0, missing=0, late=0, duplicates=0, undelivered=0,
                            malformed=0, errors=0, end_of_session=1)
            counters.update(overrides)
            check(binary, packets, "--verify", reference, expected=5, timeout_ms=1000, reject=reject,
                  messages=5 - counters["undelivered"], reference_messages=matched,
                  matched_prefix_bytes=sum(map(len, records[:matched])), **counters)

        verify([first, middle, last, end], 5, reject=False, type_W=1, type_h=1, type_N=1, type_B=1, type_O=1)
        verify([first, last, end], 2, gaps=1, missing=2, undelivered=2,
               reference_error="sequence", reference_first_unmatched=3)
        verify([first, middle, middle, last, end], 5, duplicates=2)
        # Late messages heal the gap but cannot be published out of order.
        verify(reordered, 2, gaps=1, late=2, undelivered=2,
               reference_error="sequence", reference_first_unmatched=3)
        check(binary, reordered, expected=5, reject=True, gaps=1, late=2, missing=0,
              undelivered=2, latency_samples=3, timestamp_errors=0)
        # Without any end marker, only the independent expected count reveals tail loss.
        verify([first, middle], 4, missing=1, undelivered=1, end_of_session=0,
               reference_error="incomplete", reference_first_unmatched=5)
        # Same type, length and sequence. Flip a bit in the Broken Trade match number.
        verify([first, middle[:-1] + bytes([middle[-1] ^ 1]), last, end], 3,
               reference_error="payload", reference_first_unmatched=4)
        print(f"{binary.name} passed clean replay and injected fault checks")


def test(binary):
    header = struct.Struct("!10sQH")
    session = b"TICKRING01"
    first = (header.pack(session, 1, 2) + struct.pack("!Hc10xc", 12, b"S", b"O")
             + struct.pack("!Hc10xQ", 19, b"D", 42))
    heartbeat = header.pack(session, 3, 0)
    last = header.pack(session, 3, 1) + struct.pack("!Hc10xc", 12, b"S", b"C")
    end = header.pack(session, 4, 0xFFFF)
    complete = [first, heartbeat, last, end, end, end]
    clean = dict(messages=3, data_packets=2, heartbeats=1, end_markers=3,
                 type_S=2, type_D=1, latency_samples=3, timestamp_errors=0,
                 gaps=0, missing=0, malformed=0, errors=0)
    check(binary, complete, **clean)
    check(binary, complete, "--udp", **clean)
    check(binary, complete, "--xdp-mode", "generic", "--wait", "block", "--ring-size", "64", **clean)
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
    if not __debug__:
        sys.exit("live feed tests require Python assertions")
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
        build = Path(sys.argv[1]).resolve()
        test(build / "xdp-recv")
        with tempfile.TemporaryDirectory() as tmp:
            test_faults(build, Path(tmp) / "reference.itch")
