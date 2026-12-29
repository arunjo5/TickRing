"""Drive the Linux receiver directly, without the TickRing sender or checker."""

import select
import socket
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

RECV = sys.argv[1]
HOST = "127.0.0.1"
SESSION = b"TICKRING01"
HEADER = struct.Struct("!10sQH")
START = struct.pack("!HcHH6sc", 12, b"S", 0, 1, bytes(6), b"O")
ADD = struct.pack("!HcHH6sQcI8sI", 36, b"A", 1, 2, bytes(6), 42, b"B", 100, b"TEST    ", 12345)
STOP = struct.pack("!HcHH6sc", 12, b"S", 0, 3, bytes(6), b"C")


def check(expected, packets, *options, reject=False, **counters):
    cmd = [RECV, HOST, "0", "--expect", str(expected), "--timeout-ms", "500", *options]
    with subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as proc:
        try:
            assert select.select([proc.stdout], [], [], 4)[0], "receiver did not start"
            ready = proc.stdout.readline().split()
            assert len(ready) == 2 and ready[0] == "ready", (cmd, ready)
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as peer:
                for packet in packets:
                    peer.sendto(packet, (HOST, int(ready[1])))
            out, err = proc.communicate(timeout=4)
        finally:
            if proc.poll() is None:
                proc.kill()
    assert (proc.returncode > 0 if reject else proc.returncode == 0), (cmd, out, err)
    stats = dict(line.split() for line in out.splitlines() if len(line.split()) == 2)
    if not reject:
        first = int(stats["first_decode_batch_ns"])
        last = int(stats["last_decode_batch_ns"])
        count = int(stats["first_decode_batch_messages"])
        assert 0 < count <= expected and 0 < first <= last, out
        if count == expected:
            assert first == last, out  # Draining end markers cannot extend the data interval.
        counters.update(messages=expected, gaps=0, missing=0, undelivered=0, duplicates=0, late=0,
                        malformed=0, truncated=0, errors=0, end_of_session=1)
    else:
        assert not any("decode_batch" in key for key in stats), out
    for key, value in counters.items():
        assert f"{key} {value}" in out.splitlines(), (key, value, out, err)
    if "--latency" in options and reject:
        assert "p50_ns " not in out, out
    if "--latency" in options and not reject:
        assert int(stats["latency_samples"]) == expected, out
        assert 0 <= int(stats["p50_ns"]) <= int(stats["p99_ns"]) <= int(stats["p999_ns"]), out


def test_batches():
    # Reuse receive slots many times. Each data packet contributes two latency
    # samples, while heartbeats and repeated end markers contribute none.
    session = b"NASDAQ0001"
    packets = [HEADER.pack(session, seq, 2) + START + ADD for seq in range(1, 65, 2)]
    packets.insert(8, HEADER.pack(session, 17, 0))
    packets += [HEADER.pack(session, 65, 0xFFFF)] * 3
    for wait, batch in [("block", "1"), ("spin", "2"), ("block", "64")]:
        check(64, packets, "--session", session.decode(), "--wait", wait, "--batch", batch,
              "--latency", data_packets=32, heartbeats=1, end_markers=3, type_S=32, type_A=32)

    # A truncated datagram can still have an entirely valid 1,472-byte prefix.
    full = HEADER.pack(SESSION, 1, 102) + START * 101 + ADD
    assert len(full) == 1472
    end = HEADER.pack(SESSION, 103, 0xFFFF)
    check(102, [full, end], type_S=101, type_A=1)
    check(102, [full + b"!", end], reject=True, truncated=1, messages=0)


def test_session(path):
    first = HEADER.pack(SESSION, 1, 2) + START + ADD
    last = HEADER.pack(SESSION, 3, 1) + STOP
    end = HEADER.pack(SESSION, 4, 0xFFFF)
    check(3, [first, last, end], data_packets=2, type_S=2, type_A=1)
    check(3, [HEADER.pack(SESSION, 1, 0), first, last, end], "--batch", "1",
          first_decode_batch_messages=2, heartbeats=1)
    check(3, [last, end], "--latency", reject=True, gaps=1, missing=2)
    check(3, [last, first, end], reject=True, gaps=1, late=2, missing=0, undelivered=2)
    overlap = HEADER.pack(SESSION, 2, 2) + ADD + STOP
    check(3, [first, overlap, end], "--latency", reject=True, messages=3, data_packets=2,
          duplicates=1, missing=0, undelivered=0, type_S=2, type_A=1, latency_samples=3)
    check(3, [first, first, last, end], reject=True, duplicates=2)
    check(3, [first], "--wait", "block", reject=True, missing=1, end_of_session=0)
    check(3, [first, last], "--wait", "spin", reject=True, missing=0, end_of_session=0)
    check(3, [first, HEADER.pack(SESSION, 3, 0xFFFF)], reject=True, missing=1)
    check(3, [HEADER.pack(b"NASDAQ0001", 1, 0), first, last, end], reject=True)
    check(3, [first[:-1], last, end], reject=True, malformed=1)
    for bad_type in (b"?", b"D"):  # Unknown type and known type with the wrong wire length.
        bad = first.replace(b"A", bad_type, 1)
        check(3, [bad, last, end], reject=True, malformed=1)

    path.write_bytes(START + ADD + STOP)
    check(3, [first, overlap, end], "--verify", path, reject=True, duplicates=1,
          matched_prefix_bytes=len(START + ADD + STOP))
    check(3, [first, last, end], "--verify", path, type_S=2, type_A=1)
    check(2, [first, HEADER.pack(SESSION, 3, 0xFFFF)], "--verify", path, type_S=1, type_A=1)
    # Valid ITCH with the correct type and sequence but a different price.
    changed = first[:-1] + bytes([first[-1] ^ 1])
    check(3, [changed, last, end], "--verify", path, reject=True, matched_prefix_bytes=len(START))

    # A loss followed by the same bytes must stop the verified prefix.
    path.write_bytes(START * 3)
    repeated = [HEADER.pack(SESSION, seq, 1) + START for seq in (1, 3)]
    check(3, [*repeated, end], "--verify", path, reject=True, missing=1,
          matched_prefix_bytes=len(START))


def test_options(path):
    for args in [("--expect", "0"), ("--rcvbuf", "0"), ("--batch", "0"), ("--batch", "65"), ("--wait", "forever"),
                 ("--session", "short"), ("--latency", "--verify", path), ("--device", "lo")]:
        cmd = [RECV, HOST, "0", "--expect", "3", "--timeout-ms", "100", *args]
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=4)
        assert result.returncode > 0 and "ready " not in result.stdout, (cmd, result)
    for args in [(), ("--interface", "0.0.0.0")]:
        cmd = [RECV, "239.192.0.1", "0", "--expect", "3", "--device", "lo", *args]
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=4)
        assert result.returncode > 0 and "--interface" in result.stderr, (cmd, result)


with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / "input.itch"
    test_batches()
    test_session(source)
    test_options(source)
