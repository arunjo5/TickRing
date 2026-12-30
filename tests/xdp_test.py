"""Run as root on Linux with a build directory. Only use private veth devices."""

import json
import os
import select
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
from contextlib import ExitStack, contextmanager
from pathlib import Path

TX = f"tickring-test-tx-{os.getpid()}"
RX = f"tickring-test-rx-{os.getpid()}"
ADDRESS = "192.0.2.2"

# Only the stale-checksum fixture supplies its own UDP header.
SEND = """
import socket, sys
kind = socket.SOCK_RAW if sys.argv[3] == "raw" else socket.SOCK_DGRAM
with socket.socket(socket.AF_INET, kind, socket.IPPROTO_UDP) as peer:
    for packet in sys.argv[4:]:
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
CAPTURE = """
import select, socket, sys
with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as peer:
    peer.bind((sys.argv[1], 18000))
    peer.settimeout(6)
    print("ready", flush=True)
    for _ in range(6):
        packet, origin = peer.recvfrom(65535)
        assert origin == ('192.0.2.1', 17000), origin
        print(packet.hex())
    assert not select.select([peer], [], [], 0.1)[0], "unexpected extra datagram"
"""


def send(port, packets, *, raw=False):
    subprocess.run(["ip", "netns", "exec", TX, sys.executable, "-c", SEND, ADDRESS,
                    str(port), "raw" if raw else "udp", *(p.hex() for p in packets)], check=True, timeout=4)


def overflow_queue(proc, packets):
    # Pause only the consumer. The kernel continues to fill the queue.
    proc.send_signal(signal.SIGSTOP)
    try:
        _, status = os.waitpid(proc.pid, os.WUNTRACED)
        assert os.WIFSTOPPED(status)
        send(18000, packets[:-2])
        time.sleep(0.05)
    finally:
        proc.send_signal(signal.SIGCONT)
    # Drain before the final data record and EOS. SO_RXQ_OVFL reports
    # the cumulative drop count only on a subsequent successful enqueue.
    time.sleep(0.05)
    send(18000, packets[-2:])


@contextmanager
def started(command, ready):
    # Successive fixtures reuse our private veth. Linux can release the old
    # XSK pool on a deferred worker after the process and its XDP link exit.
    for attempt in range(5):
        with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as proc:
            try:
                assert select.select([proc.stdout], [], [], 5)[0], "startup timed out"
                line = proc.stdout.readline().strip()
                if (line == "xdp-recv: bind AF_XDP copy: Device or resource busy" and attempt < 4
                        and proc.wait(timeout=1) > 0 and not attached()):
                    print("waiting for test veth queue release", file=sys.stderr)
                    time.sleep(0.05)
                    continue
                assert line == ready, (command, line)
                yield proc
                return
            finally:
                if proc.poll() is None:
                    proc.kill()


def attached():
    link = subprocess.check_output(["ip", "-n", RX, "-j", "link", "show", "dev", "listen"])
    return json.loads(link)[0].get("xdp")


def check(binary, packets, *options, expected=3, timeout_ms=5000, reject=False,
          overflow=False, raw=False, **counters):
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
        if overflow:
            overflow_queue(proc, packets)
        else:
            send(18000, packets, raw=raw)
        # readline() can already have buffered counters following "ready".
        proc.wait(timeout=7)
        out = proc.stdout.read()
    assert not attached(), "receiver left XDP attached"
    assert proc.returncode == int(reject), (cmd, proc.returncode, out)
    if reject:
        assert not any(label in out for label in (
            "p50_ns ", "p99_ns ", "p999_ns ", "latency_bin_ns ", "decode_batch")), out
    else:
        stats = dict(line.split() for line in out.splitlines() if len(line.split()) == 2)
        assert 0 < int(stats["first_decode_batch_messages"]) <= expected, out
        assert 0 < int(stats["first_decode_batch_ns"]) <= int(stats["last_decode_batch_ns"]), out
    if xdp:
        counters.update(xdp_mode="generic" if "generic" in options else "native",
                        xdp_action="pass" if "--udp" in options else "redirect",
                        xdp_matched=len(packets), xdp_other_queue=0, redirect_errors=0)
        counters.setdefault("stamp_collisions", 0)
        if "--udp" not in options:
            ring = int(options[options.index("--ring-size") + 1]) if "--ring-size" in options else 16384
            counters.update(bind_mode="copy", rx_wakeup="explicit", umem_bytes=(ring + 64) * 4096,
                            rx_dropped=0, rx_invalid_descs=0,
                            rx_ring_full=0, rx_fill_ring_empty_descs=0)
            counters.setdefault("checksum_errors", 0)
    else:
        counters.update(socket_drops=0, truncated=0, control_truncated=0)
    if overflow:
        # One record per datagram. Socket capacity varies across kernels,
        # so compare actual transport losses with the sequence tracker.
        label = "rx_ring_full" if xdp else "socket_drops"
        drops = int(next(line.split()[1] for line in out.splitlines() if line.startswith(label + " ")))
        assert 0 < drops < expected - 1, out
        counters[label] = drops
        counters.update(missing=drops, undelivered=drops, messages=expected - drops,
                        latency_samples=expected - drops)
    for key, value in counters.items():
        assert f"{key} {value}" in out.splitlines(), (cmd, key, value, out)


def test_device_link(build, reference):
    reference.write_bytes(b"".join(struct.pack("!Hc10xc", 12, b"S", code) for code in (b"O", b"C")))
    tx = ["ip", "netns", "exec", TX, build / "itch-replay", reference]
    options = ["18000", "--device", "feed", "--interface", "192.0.2.1", "--source-port", "17000", "--max"]
    local = subprocess.run([*tx, "192.0.2.1", *options], capture_output=True, text=True, timeout=4)
    assert local.returncode > 0 and "destination is local" in local.stderr, local
    for group, receiver, flags in [
        (ADDRESS, ["udp-recv"], ["--device", "listen"]),
        (ADDRESS, ["xdp-recv", "listen"], ["--latency", "--udp"]),
        (ADDRESS, ["xdp-recv", "listen"], ["--latency"]),
        ("239.192.0.1", ["udp-recv"], ["--device", "listen", "--interface", ADDRESS]),
    ]:
        cmd = ["ip", "netns", "exec", RX, build / receiver[0], *receiver[1:], group, "18000",
               "--expect", "2", "--timeout-ms", "2000", *flags]
        with started(cmd, "ready 18000") as proc:
            sent = subprocess.check_output([*tx, group, *options], text=True, timeout=4)
            assert {"tx_device feed", "source_port 17000", "multicast_loop 0",
                    "input_offset_bytes 0", "input_bytes 28"} <= set(sent.splitlines()), sent
            proc.wait(timeout=4)
            out = proc.stdout.read()
        assert proc.returncode == 0 and not attached(), (cmd, out)
        assert {"rx_device listen", "messages 2", "missing 0", "end_markers 3"} <= set(out.splitlines()), out

    # A real NIC can hash the flow onto another queue. The pass probe
    # must surface the observed queue without publishing any latency.
    cmd = ["ip", "netns", "exec", RX, build / "xdp-recv", "listen", ADDRESS, "18000",
           "--queue", "1", "--expect", "2", "--latency", "--udp", "--timeout-ms", "2000"]
    with started(cmd, "ready 18000") as proc:
        subprocess.check_output([*tx, ADDRESS, *options], timeout=4)
        proc.wait(timeout=4)
        out = proc.stdout.read()
    assert proc.returncode == 1 and "xdp_other_queue 4" in out and "p50_ns" not in out, out
    assert any(row.startswith("xdp_last_other_queue_cpu_") and row.endswith(" 0")
               for row in out.splitlines()), out


def test_xdp_sender(build, reference):
    net = ["ip", "netns", "exec", TX]
    subprocess.run([*net, "ping", "-I", "feed", "-c", "1", "-W", "1", ADDRESS],
                   check=True, stdout=subprocess.DEVNULL, timeout=4)
    command = [*net, build / "xdp-replay", reference, ADDRESS, "18000", "--device", "feed",
               "--interface", "192.0.2.1", "--source-port", "17000"]
    copy = [*command, "--bind", "copy", "--queue", "0"]

    def check_tx(out, packets):
        fields = dict(line.split() for line in out.splitlines() if len(line.split()) == 2)
        frames = packets + int(fields["heartbeats"]) + 3
        assert {"tx_backend af_xdp", "tx_queue 0", "tx_bind_mode copy", "tx_outstanding 0",
                f"tx_submitted {frames}", f"tx_completed {frames}", "tx_invalid_descs 0",
                f"data_packets {packets}", f"sender_lateness_samples {packets}", "end_markers 3",
                f"tx_completion_lateness_samples {packets}"
                } <= set(out.splitlines()), out
        assert int(fields["tx_data_drain_ns"]) >= 0, out
        return frames

    # First two records of 12302019, an event and an odd-length directory block.
    # At 220x speed the 282 s gap crosses exactly one heartbeat deadline.
    event = bytes.fromhex("000c53000000000a11ea0e8c434f")
    directory = bytes.fromhex("002752000100000a53a288705841202020202020204e20000000644e435a20504e20314e000000004e")
    reference.write_bytes(event + event + directory + directory)
    # This veth has only queue 0 and cannot bind in forced zero-copy mode.
    for mode, queue in [("copy", "1"), ("zero-copy", "0")]:
        failed = subprocess.run([*command, "--queue", queue, "--bind", mode, "--wait-start", "--max"],
                                input="", capture_output=True, text=True, timeout=4)
        assert failed.returncode > 0 and failed.stderr and "prepared" not in failed.stdout, failed
    header = struct.Struct("!10sQH")
    session = b"NASDAQ0001"
    end = header.pack(session, 3, 0xFFFF)
    expected = [header.pack(session, 1, 1) + event, header.pack(session, 2, 0),
                header.pack(session, 2, 1) + directory, end, end, end]
    sliced = [*copy, "--session", session.decode(), "--offset", str(len(event)), "--limit", "2",
              "--speed", "220", "--wait-start"]
    # Start the independent UDP listener before cancelling. Any leaked data or
    # control frame will appear in the exact wire comparison below.
    with started(["ip", "netns", "exec", RX, sys.executable, "-c", CAPTURE, ADDRESS], "ready") as peer:
        for cancel in ("", "abort\n"):
            failed = subprocess.run(sliced, input=cancel, capture_output=True, text=True, timeout=4)
            assert failed.returncode > 0 and failed.stdout == "prepared\n", failed
        sent = subprocess.run(sliced, input="go\n", capture_output=True, text=True, timeout=5, check=True)
        assert check_tx(sent.stdout, 2) == len(expected)
        peer.wait(timeout=5)
        lines = peer.stdout.read().splitlines()
        assert peer.returncode == 0 and lines == [packet.hex() for packet in expected], lines

    # One unique Delete per datagram. A non-divisor batch and partial tail
    # force repeated ring wrap and frame recycling through the completion queue.
    count = 3 * 4096 + 17
    records = b"".join(struct.pack("!HcHH6sQ", 19, b"D", 1, i, i.to_bytes(6, "big"), i + 1)
                       for i in range(count))
    reference.write_bytes(records)
    rx = ["ip", "netns", "exec", RX, build / "xdp-recv", "listen", ADDRESS, "18000",
          "--queue", "0", "--xdp-mode", "native", "--bind", "copy", "--expect", str(count),
          "--verify", reference, "--timeout-ms", "4000"]
    with started(rx, "ready 18000") as proc:
        assert attached()["mode"] == 1
        out = subprocess.check_output([*copy, "--payload", "41", "--batch", "37", "--rate", "25000"],
                                      text=True, timeout=6)
        frames = check_tx(out, count)
        proc.wait(timeout=6)
        received = proc.stdout.read()
    assert proc.returncode == 0 and not attached(), received
    assert {"bind_mode copy", "xdp_action redirect", f"xdp_matched {frames}", "checksum_errors 0",
            f"matched_prefix_bytes {len(records)}", f"reference_messages {count}", f"messages {count}",
            f"data_packets {count}", "missing 0", "duplicates 0", "end_markers 3"
            } <= set(received.splitlines()), received
    # The same flow through XDP_PASS supplies one entry timestamp per
    # packet. Only the planned bins are deterministic under VM scheduling.
    ingress = ["ip", "netns", "exec", RX, build / "xdp-recv", "listen", ADDRESS, "18000",
               "--udp", "--arrival-bins", "25000", "--expect", str(count), "--timeout-ms", "4000"]
    with started(ingress, "ready 18000") as proc:
        out = subprocess.check_output([*copy, "--payload", "41", "--rate", "25000"], text=True, timeout=6)
        check_tx(out, count)
        received, _ = proc.communicate(timeout=6)
    assert proc.returncode == 0 and not attached(), received
    assert "unscored_profile ingress" in received and "p50_ns" not in received, received
    bins = [list(map(int, line.split()[1:])) for line in received.splitlines() if line.startswith("ingress_bin_ms ")]
    assert sum(actual for _, _, actual in bins) == count
    assert {i: n for i, n, _ in bins if n} == {i: min(25, count - 25*i) for i in range((count + 24)//25)}
    print("xdp-replay passed wire, cancellation, bind mode, recycling and arrival checks")


def test_transport(build):
    def packet(seq):
        return struct.pack("!10sQHHcHH6sc", b"TICKRING01", seq, 1, 12, b"S", 0, seq, bytes(6), b"S")

    def end(seq):
        return struct.pack("!10sQH", b"TICKRING01", seq, 0xFFFF)

    def udp(payload):
        # All fixture lengths are even. Compute the checksum independently
        # over the IPv4 pseudoheader, UDP header and unmodified payload.
        length = 8 + len(payload)
        pseudo = struct.pack("!4s4sBBH", socket.inet_aton("192.0.2.1"), socket.inet_aton(ADDRESS),
                             0, socket.IPPROTO_UDP, length)
        header = struct.pack("!HHHH", 17000, 18000, length, 0)
        total = sum(word for word, in struct.iter_unpack("!H", pseudo + header + payload))
        while total > 0xFFFF:
            total = (total >> 16) + (total & 0xFFFF)
        return header[:6] + struct.pack("!H", (0xFFFF - total) or 0xFFFF) + payload

    def udp_checksum_errors():
        snmp = subprocess.check_output(["ip", "netns", "exec", RX, "cat", "/proc/net/snmp"], text=True)
        names, values = [line.split() for line in snmp.splitlines() if line.startswith("Udp:")]
        return int(values[names.index("InCsumErrors")])

    burst = [packet(seq) for seq in range(1, 194)] + [end(194)]
    stale = [udp(p) for p in (packet(1), packet(2), packet(3), end(4))]
    stale[1] = stale[1][:-1] + bytes([stale[1][-1] ^ 1])
    for binary in (build / "udp-recv", build / "xdp-recv"):
        xdp = binary.name == "xdp-recv"
        options = ("--ring-size", "64") if xdp else ("--rcvbuf", "8192")
        check(binary, burst, *options, expected=193, reject=True, overflow=True, gaps=1,
              late=0, duplicates=0, malformed=0, timestamp_errors=0, end_of_session=1)
        before = udp_checksum_errors()
        check(binary, stale, reject=True, raw=True, gaps=1, missing=1, undelivered=1,
              messages=2, latency_samples=2, timestamp_errors=0, end_of_session=1,
              **({"checksum_errors": 1} if xdp else {}))
        assert udp_checksum_errors() - before == (0 if xdp else 1)
        print(f"{binary.name} passed receive queue overflow and UDP checksum checks")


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
        device = ["listen"] if binary.name == "xdp-recv" else []
        for flags in (["--latency", "--verify", reference], ["--verify", reference, "--latency"]):
            invalid = subprocess.run(["ip", "netns", "exec", RX, binary, *device, ADDRESS, "18000",
                                      "--expect", "5", *flags], capture_output=True, text=True, timeout=4)
            assert invalid.returncode > 0 and "run --latency and --verify separately" in invalid.stderr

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
        early = header.pack(b"TICKRING01", 5, 0xFFFF)
        verify([first, middle, early, last, end], 5, malformed=1, end_markers=1)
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
    check(binary, [header.pack(session, 1, 0), first, last, end], "--batch", "1",
          first_decode_batch_messages=2, heartbeats=1)
    check(binary, complete, "--xdp-mode", "generic", "--wait", "block", "--ring-size", "64", **clean)
    # An impossible combination must not silently fall back to copy mode.
    for flags in (["--xdp-mode", "generic", "--bind", "zero-copy"],
                  ["--bind", "copy", "--implicit-wakeup"], ["--udp", "--latency", "--implicit-wakeup"]):
        invalid = subprocess.run(["ip", "netns", "exec", RX, binary, "listen", ADDRESS, "18000",
                                  "--expect", "3", *flags], capture_output=True, text=True, timeout=4)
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
        test_transport(build)
        with tempfile.TemporaryDirectory() as tmp:
            test_device_link(build, Path(tmp) / "link.itch")
            if (build / "xdp-replay").is_file():
                test_xdp_sender(build, Path(tmp) / "tx.itch")
            test_faults(build, Path(tmp) / "reference.itch")
