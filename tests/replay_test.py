"""Check both Linux programs against an independent UDP peer on loopback."""

import select
import socket
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

REPLAY, CHECK = sys.argv[1:]
HOST = "127.0.0.1"
SESSION = b"TICKRING01"
HEADER = struct.Struct("!10sQH")


def event(code, ns):
    return struct.pack("!HcHH6sB", 12, b"S", 0, 0, ns.to_bytes(6, "big"), code)


def capture(path, *options, reject=False, gso_packets=None):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as peer:
        peer.bind((HOST, 0))
        cmd = [REPLAY, path, HOST, str(peer.getsockname()[1]), *options]
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=6)
        if reject:
            assert result.returncode > 0 and result.stderr, (cmd, result)
            return
        assert result.returncode == 0, (cmd, result.stderr)
        if gso_packets is not None:
            assert f"gso_packets {gso_packets}" in result.stdout.splitlines(), result.stdout
        # The sender has exited. All of these tiny datagrams fit in the UDP queue.
        packets = []
        while select.select([peer], [], [], 0)[0]:
            packets.append(peer.recv(65535))
        return packets


def check(path, packets, *, reject=False, counter=None):
    cmd = [CHECK, path, HOST, "0", "--timeout-ms", "500"]
    with subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as proc:
        try:
            assert select.select([proc.stdout], [], [], 4)[0], "checker did not start"
            ready = proc.stdout.readline().split()
            assert len(ready) == 2 and ready[0] == "ready", ready
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as peer:
                for packet in packets:
                    peer.sendto(packet, (HOST, int(ready[1])))
            out, err = proc.communicate(timeout=4)
        finally:
            if proc.poll() is None:
                proc.kill()
    if reject:
        assert proc.returncode > 0 and err, (packets, out, err)
    else:
        assert proc.returncode == 0, (out, err)
    if counter:
        assert counter in out.splitlines(), (counter, out, err)


def test(path):
    records = [event(code, 10_000_000_000 + i) for i, code in enumerate(b"OSQMEC")]
    day = b"".join(records)
    path.write_bytes(day)

    # Exactly four length-prefixed System Events fit beside the 20-byte header.
    first = HEADER.pack(SESSION, 1, 4) + day[:56]
    last = HEADER.pack(SESSION, 5, 2) + day[56:]
    end = HEADER.pack(SESSION, 7, 0xFFFF)
    assert capture(path, "--max", "--payload", "76", "--batch", "1") == [first, last] + [end] * 3
    custom = b"NASDAQ0001"
    limited = capture(path, "--session", custom.decode(), "--rate", "50000", "--limit", "5")
    assert limited == [HEADER.pack(custom, 1, 5) + day[:70]] + [HEADER.pack(custom, 6, 0xFFFF)] * 3

    for args in [("--speed", "0"), ("--rate", "0"), ("--max", "--rate", "1"),
                 ("--session", "short"), ("--batch", "0")]:
        capture(path, *args, reject=True)

    heartbeat = HEADER.pack(SESSION, 5, 0)
    check(path, [first, heartbeat, last, end], counter="missing 0")
    check(path, [first, end], reject=True, counter="missing 2")
    check(path, [first, first, last, end], reject=True, counter="duplicates 4")
    check(path, [first, last], reject=True)  # Missing terminal control.
    check(path, [first, HEADER.pack(SESSION, 5, 0xFFFF)], reject=True)  # Premature EOS.
    check(path, [first, HEADER.pack(SESSION, 5, 0xFFFF), last, end], reject=True, counter="missing 0")
    check(path, [first, last, HEADER.pack(SESSION, 100, 0xFFFF), end],
          reject=True, counter="missing 0")  # Ignore bogus ranges outside the source.
    check(path, [HEADER.pack(custom, 1, 0), first, last, end], reject=True)
    check(path, [first[:-1], first, last, end], reject=True)
    check(path, [first, last[:-1] + b"O", end], reject=True)  # Right sequence, wrong payload.

    # A two-record gap spans a heartbeat. Check sequence semantics, not wall-clock jitter.
    start, stop = event(ord("O"), 0), event(ord("C"), 1_200_000_000)
    path.write_bytes(start + stop)
    packets = capture(path, "--speed", "1")
    assert packets == [HEADER.pack(SESSION, 1, 1) + start, HEADER.pack(SESSION, 2, 0),
                       HEADER.pack(SESSION, 2, 1) + stop] + [HEADER.pack(SESSION, 3, 0xFFFF)] * 3

    for malformed in [b"\0", day[:-1], b"\0\x01?"]:
        path.write_bytes(malformed)
        capture(path, "--max", reject=True)


def test_segmentation(path):
    # Runs of unequal strides and a tail below the segmentation threshold.
    short = event(ord("O"), 0)
    delete = struct.pack("!Hc18x", 19, b"D")
    # The 35-byte block budget fits a delete plus an event exactly.
    # Verify the partial final group when the limit cuts through the file.
    path.write_bytes(delete + short * 2 + delete * 3)
    expected = [HEADER.pack(SESSION, 1, 2) + delete + short,
                HEADER.pack(SESSION, 3, 2) + short + delete,
                HEADER.pack(SESSION, 5, 1) + delete] + [HEADER.pack(SESSION, 6, 0xFFFF)] * 3
    for pacing in [("--max",), ("--rate", "100000")]:
        assert capture(path, *pacing, "--limit", "5", "--payload", "55", "--batch", "2") == expected

    path.write_bytes(short * 5 + delete * 5 + short * 2)
    options = ("--max", "--payload", "41")
    expected = capture(path, *options, gso_packets=0)
    assert capture(path, *options, "--gso", gso_packets=10) == expected
    assert capture(path, *options, "--gso", "--batch", "3", gso_packets=0) == expected

    # At this stride only 44 datagrams fit in one IPv4 UDP send. A batch of
    # 64 descriptors must be split without truncating a packet or its header.
    path.write_bytes(short * (49 * 103 + 1))
    options = ("--max", "--batch", "64")
    expected = capture(path, *options)
    assert len(expected) == 50 + 3 and len(expected[0]) == 1462
    assert capture(path, *options, "--gso", gso_packets=49) == expected


with tempfile.TemporaryDirectory() as tmp:
    test(Path(tmp) / "input.itch")
    test_segmentation(Path(tmp) / "gso.itch")
