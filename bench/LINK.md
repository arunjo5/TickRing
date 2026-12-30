# Testing over a dedicated Ethernet link

Run the coordinator on the receiver. Both receivers use the **same** Linux NIC, queue and CPU in alternating trials. A second Linux server replays the day. SSH carries commands and counters. The feed travels over a separate private link.

```text
  Sender                                         Receiver
  day.itch                                       day.itch for verification
      │                                              │
  itch-replay or xdp-replay ── MoldUDP64 ──► NIC ──► UDP or AF_XDP ──► ITCH
```

## Before running

1. Confirm the provider permits sustained private UDP traffic. Use dedicated, directly connected or switched Ethernet ports with untagged private IPv4 addresses, MTU at least 1450 and no management traffic. Avoid bonds, VLAN subinterfaces, public addresses and default-route devices. Confirm the receiver driver supports native XDP. Zero-copy is a separate capability.
2. On both hosts use the same source revision and the [Linux prerequisites](../README.md#run-on-linux), plus Git, systemd-detect-virt, iputils-ping and OpenSSH. Prepare the pinned input locally on **each** host. The release build, tests, download and SHA-256 check run before measurement.

    ```sh
    ./scripts/verify-day.sh --both
    gzip -dc data/12302019.NASDAQ_ITCH50.gz > build/day.itch
    ```

3. Use a working SSH alias from RX to TX over the management network. The coordinator needs noninteractive `sudo -n` on both endpoints for device access and namespace commands. Review commands and use trusted builds, paths and configuration. By default the runner leaves NIC tuning to the operator.
4. Save a local `build/link.json` on the receiver. Replace the example addresses, devices, SSH alias and absolute sender paths. Use a queue that receives this flow. Keep the source and destination ports fixed across both paths.

```json
{
  "tx": {
    "ssh": "tickring-sender", "device": "enp2s0", "ip": "10.42.0.1",
    "build": "/opt/TickRing/build", "day": "/opt/TickRing/build/day.itch"
  },
  "rx": {"device": "enp2s0", "ip": "10.42.0.2"},
  "queue": 0, "source_port": 18001, "bind": "copy"
}
```

## Choose the sender independently of the receiver

The example uses the UDP sender (`itch-replay`). The top-level `bind` and `queue` configure the **receiver**. To switch to AF_XDP TX (`xdp-replay`), add `"bind": "copy"` or `"bind": "zero-copy"` **inside `tx`**. The optional `tx.queue` selects an existing transmit queue and defaults to 0. Omit both `tx.bind` and `tx.queue` to return to UDP. Keep the same sender for both receivers in a sweep. Compare senders in separate output directories at the same rates and CPU placement.

AF_XDP TX builds Ethernet frames with software IPv4 and UDP checksums. The runner resolves the peer on the private link before frame preparation and checks both ports again before dispatch. Zero-copy TX requires driver support and a free native XDP attachment point. Keep `pass.bpf.o` beside `xdp-replay` on the sender. The runner hashes both files and the sender attaches [a native XDP_PASS program](../src/xdp/pass.bpf.c) to enable the driver's XDP rings while leaving incoming traffic such as ARP with Linux. Copy TX skips this attachment. A failed bind stops the trial without falling back to another mode.

On drivers that reset coalescing on XDP attach, disable adaptive moderation and set fixed RX and TX timers with `ethtool -C` on each affected private NIC. Add `"restore_coalescing": true` inside `tx`, `rx` or both as appropriate. The runner reapplies those initial timers if necessary, verifies the entire `ethtool -c` report before dispatch, records it in `trials.jsonl` and restores it after detach. A mismatch blocks the run.

By default AF_XDP RX binds with `XDP_USE_NEED_WAKEUP` and kicks the driver when requested. For zero-copy RX, `"wakeup": "implicit"` inside `rx` selects `--implicit-wakeup`, omitting the flag. The receiver reports the mode and number of kicks. The scorer rejects a mismatch. This setting leaves UDP and both transmitters unchanged. [Test it on your driver](../DESIGN.md#who-wakes-the-rx-queue).

For the [Dallas experiment](../results/dal10/README.md) keep UDP TX, change the top-level `bind` to `"zero-copy"` and enable `rx.restore_coalescing` **before** probing. Use the recorded CPU, queue, interrupt and NUMA settings.

On one machine with two physically connected ports, omit `ssh`, `build` and `day` and set `"netns": "sender"` in `tx`. The sending NIC and its address must already be inside that separate network namespace. Use different CPU cores. For VM testing only, `--lab` accepts virtual devices and marks the result as development data. A veth sender needs TX checksums completed in software.

## Test first, then measure

```sh
./bench/compare.py build/day.itch build/probe --link build/link.json --probe
```

For every trial the sender prepares the input first and waits for the receiver and both link checks before sending. Keep SSH standard input enabled for this handshake.

The probe checks both endpoint configurations and input hashes, then sends 100,000 messages to each path at a requested 500,000 messages/s. It checks native XDP pass and redirect, timing coverage, the selected queue and transport counters. There is no fallback to generic XDP or a different bind mode. If `xdp_other_queue` is nonzero, check `xdp_last_other_queue_cpu_*` in `probe-0-udp.log` for the observed queue and verify receive steering for UDP destination port 18000. Repeat the probe after changing either bind mode.

For each hardware trial the runner saves compressed before/after snapshots from both endpoints with driver counters, qdisc statistics and NIC interrupt counts. These bracket setup and teardown as well as replay. Check them for flow control, drops, IRQ movement and counters that reset on attach. The scorer cannot infer these effects from driver-specific counter names.

For the full comparison use a fresh results directory. The default CPU IDs are 2 on TX and 3 on RX. Choose physical cores local to the NIC. Keep queue interrupt placement fixed across both arms. Check pause settings with `ethtool -a` and the driver counters for pause frames. Flow control can throttle the sender when the receiver falls behind. Treat any such point as inconclusive. Keep the rate grid within the permitted link capacity. This example repeats the Dallas rate sweep on two machines with CPU 6 available on each.

```sh
./bench/compare.py build/day.itch build/trials --link build/link.json --tx-cpu 6 --rx-cpu 6 \
  --latency paced --latency-rate 5000000 --rates 12000000 14000000 16000000 18000000
```

The full run includes the probe, field-by-field verification of both paths and the [paired workload schedule](../DESIGN.md#benchmark-protocol). Before each dispatch the runner checks carrier and uses ping to resolve each peer on the test link. A permanent neighbor entry must answer ping because it persists even if the peer goes offline. Verify at a lower rate with `--verify-rate N` if needed. A failed probe or verification stops the run. A failed measured point remains in the logs and returns a nonzero sweep status. Inspect `trials.jsonl` and the raw logs even when `summary.json` exists.

To [repeat the original Toronto sender comparison](../results/tor04/README.md#repeat-on-two-hosts), select zero-copy RX and enable fixed timer restoration on both ports. The wrapper generates separate link files for the two senders.

```sh
python3 results/tor04/run.py build/link.json build/trials --baseline --both-senders
```

## Interpret sender evidence

`sent_mps` measures userspace dispatch. UDP samples the send call return. AF_XDP samples after publishing descriptors and issuing any required wakeup. Each packet in a submitted batch shares that timestamp. The sender's lateness percentiles are packet-weighted histogram upper bounds relative to the scheduled deadlines. The receiver's decode percentiles are per message. Neither dispatch nor completion measures when a packet reached the wire.

AF_XDP TX must report the requested bind mode and queue, zero invalid or outstanding descriptors, and exactly one submission and completion per data packet, heartbeat and end marker. The sender drains data before sending the end markers. `tx_completed_mps` divides the message count by `elapsed_ns + tx_data_drain_ns`. A scored latency or throughput run fails if that total exceeds the scheduled duration by more than 0.1%, even when publication finished on time. The [pacing and delivery checks](../DESIGN.md#benchmark-protocol) still apply to both senders.

Repeat the same grid for each tuning choice, including `--batch 1 --wait block`, and refine around the first failure. A result limited by sender pacing or link capacity leaves the receiver ceiling unknown. Keep the manifest, raw logs, driver counters and command with any published result. Review local paths, host aliases and private addresses before sharing. Release rented resources when finished.

## Check the offered traffic

Run a separate diagnostic for each sender before interpreting a change in tail latency. For a 20M-message prefix at 18M/s plus the real opening and closing seconds, use a new directory on each invocation.

```sh
./bench/compare.py build/day.itch build/arrival-check --link build/link.json --tx-cpu 6 --rx-cpu 6 \
  --ingress --latency open close paced --latency-rate 18000000 --limit 20000000
```

This mode runs only the selected latency workloads against native XDP pass and the UDP receiver. It skips the paired verification and scoring sweep. The receiver reconstructs deadlines from the decoded first ITCH timestamp in each exchange-time packet or the last message number of each packed packet. Each stream starts at its first data packet. Sparse `ingress_bin_ms` rows give the millisecond index, planned packet count and observed XDP entry count. A gap in the indices means both counts were zero. The diagnostic covers intervals under 120 seconds.

Check the per-trial peaks, maximum absolute cumulative gap and `shifted_packets` in `trials.jsonl`. The last metric is half the sum of absolute bin differences, a lower bound on how many packets moved between bins. Shifts within a bin and opposite shifts that cancel are invisible. The comparison includes interrupt moderation, NAPI batching and clock drift. It cannot resolve a fixed delay or locate a stall. Retain failed trials, inspect pause counters and keep these runs out of the scores.

For AF_XDP, `tx_completion_late_over_100us` and the completion percentiles include the wait until userspace first sees the completion. Every paced data packet needs a sample. The normal sender stall and late-packet gates apply through this observation, so a mid-run queue buildup can invalidate a trial even when the last packet drains promptly. Delayed polling or interrupt coalescing can also fail this conservative test. Compare with the ingress diagnostic before attributing a delay to the NIC.

## Profile the sender separately

Run from RX with `perf` installed on TX and permission to collect system-wide samples there. Use the sender's queue interrupt CPU for `IRQ_CPU`. Keep the management port separate.

```sh
IRQ_CPU=8 python3 bench/profile-tx.py build/day.itch build/prof-xdp --link build/trials/xdp.json \
  --tx-cpu 6 --rx-cpu 6 --rates 18000000 --limit 100000000
```

Repeat with `build/trials/udp.json` and a fresh output directory. The profiler holds RX at UDP, samples the two TX cores at 997 Hz and filters to the dispatch interval including data drain. One report selects the sender process on the replay core. Another includes all tasks on the IRQ core. The raw perf file stays on TX and is removed after reporting. A completed transmission with receiver loss still has diagnostic value. Check `trial.json` alongside the reports. Never include these samples in the latency or throughput scores.
