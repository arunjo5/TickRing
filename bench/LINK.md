# Testing over a dedicated Ethernet link

Run the coordinator on the receiver. Both receivers use the **same** Linux NIC, queue and CPU in alternating trials. A second Linux server replays the day. SSH carries commands and counters. The feed travels over a separate private link.

```text
  Sender                              Receiver
  day.itch                            same day.itch for verification only
      │                                   │
  itch-replay ─── MoldUDP64 unicast ───► NIC ──► UDP or AF_XDP ──► ITCH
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

On drivers that reset coalescing on XDP attach, first disable adaptive moderation and set fixed RX and TX timers with `ethtool -C` on the receiver's private NIC. Add `"restore_coalescing": true` inside `rx`. The runner reapplies those initial timers if necessary, verifies the entire `ethtool -c` report before dispatch, records it in `trials.jsonl` and restores it after detach. A mismatch blocks the run.

For the [Dallas experiment](../results/dal10/README.md) change `bind` to `"zero-copy"` and enable `restore_coalescing` **before** probing. Use the recorded CPU, queue, interrupt and NUMA settings. Copy mode is useful for a compatibility check and has a different data path.

On one machine with two physically connected ports, omit `ssh`, `build` and `day` and set `"netns": "sender"` in `tx`. The sending NIC and its address must already be inside that separate network namespace. Use different CPU cores. For VM testing only, `--lab` accepts virtual devices and marks the result as development data. A veth sender needs TX checksums completed in software.

## Test first, then measure

```sh
./bench/compare.py build/day.itch build/probe --link build/link.json --probe
```

For every trial the sender prepares the input first and waits for the receiver and both link checks before sending. Keep SSH standard input enabled for this handshake.

The probe checks both endpoint configurations and input hashes, then sends 100,000 messages to each path at a requested 500,000 messages/s. It checks native XDP pass and redirect, timing coverage, the selected queue and transport counters. There is no fallback to generic XDP or a different bind mode. If `xdp_other_queue` is nonzero, check `xdp_last_other_queue_cpu_*` in `probe-0-udp.log` for the observed queue and verify receive steering for UDP destination port 18000. Use `"bind": "zero-copy"` to test driver support in a separate probe.

For each hardware trial the runner saves compressed before/after snapshots from both endpoints with driver counters, qdisc statistics and NIC interrupt counts. These bracket setup and teardown as well as replay. Check them for flow control, drops, IRQ movement and counters that reset on attach. The scorer cannot infer these effects from driver-specific counter names.

For the full comparison use a fresh results directory. The default CPU IDs are 2 on TX and 3 on RX. Choose physical cores local to the NIC. Keep queue interrupt placement fixed across both arms. Check pause settings with `ethtool -a` and the driver counters for pause frames. Flow control can throttle the sender when the receiver falls behind. Treat any such point as inconclusive. Keep the rate grid within the permitted link capacity. This example repeats the Dallas rate sweep on two machines with CPU 6 available on each.

```sh
./bench/compare.py build/day.itch build/trials --link build/link.json --tx-cpu 6 --rx-cpu 6 \
  --latency paced --latency-rate 5000000 --rates 12000000 14000000 16000000 18000000
```

The full run includes the probe, field-by-field verification of both paths and the [paired workload schedule](../DESIGN.md#benchmark-protocol). Before each dispatch the runner checks carrier and uses ping to resolve each peer on the test link. Verify at a lower rate with `--verify-rate N` if needed. A failed probe or verification stops the run. A failed measured point remains in the logs and returns a nonzero sweep status. Inspect `trials.jsonl` and the raw logs even when `summary.json` exists.

Repeat the same grid for each tuning choice, including `--batch 1 --wait block`, and refine around the first failure. A result limited by sender pacing or link capacity leaves the receiver ceiling unknown. Keep the manifest, raw logs, driver counters and command with any published result. Review local paths, host aliases and private addresses before sharing. Release rented resources when finished.
