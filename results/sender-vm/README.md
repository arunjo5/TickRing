# Sender development runs

These are **VM diagnostics**. They do not change the [Dallas results](../dal10/README.md). The [design notes](../../DESIGN.md#af_xdp-replay) give the test environment, timing boundaries and limitations.

[The archive](runs.tar.gz) contains the raw endpoint logs including rejected trials, filtered perf reports, binary hashes and trial indexes. Local paths and invocation details were omitted from the JSON. Inspect an individual log or reconcile the archive without unpacking it.

```sh
tar -xOf results/sender-vm/runs.tar.gz final-check/verify-0-xdp.log
python3 results/sender-vm/check.py
```

| Directory | Purpose |
| --- | --- |
| `original` | Stage 7 UDP binary at `7442207`, 5M-message prefix |
| `lab1`, `verified` | First sender comparison on that prefix and first paired receiver check with full-day verification |
| `lab2` | Sender sweep on 20M messages, including separate CPU profiles |
| `batch-a32` through `batch-d32` | Preparation limits of 32, 8, 8 and 32 on the close and 20M prefix |
| `long` | Full-day senders at 16M and 18M/s, UDP receiver |
| `ingress-udp`, `ingress-xdp` | Arrival diagnostics on the same UDP receiver, changing only TX |
| `final-check` | Both receivers with per-packet TX completion timing, including full-day verification |
| `final-lab` | Follow-up sender comparison with completion timing |

The first runs through `ingress-xdp` predate per-packet completion checks. Their original issues are preserved. The offline check reconciles delivery, sequence totals, frame ownership and arrival bins across the archive, and reapplies the current timing checks to `final-check`. Run zero is a warm-up. The sender lab suffix identifies the **sender**. Paired check and ingress suffixes identify the **receiver**.

## Repeat on Linux

Use the [build and data steps](../../bench/LINK.md#before-running), a four-vCPU Linux VM, iputils-ping and perf matching the kernel. The sender lab creates and cleans up two temporary network namespaces. It requires a new output directory and returns nonzero if any trial fails, including a separate profiled trial. All logs remain available.

```sh
sudo python3 bench/sender-lab.py build/day.itch build/tx-lab --perf --limit 20000000 \
  --rates 16000000 18000000 24000000 32000000 38000000
sudo python3 bench/sender-lab.py build/day.itch build/tx-day --limit 268744780 \
  --rates 16000000 18000000 --bursts
```

For the batch experiment add `--batch 8` or `--batch 32` with `--rates 24000000 32000000 --bursts close --limit 20000000`. For the original executable use `--baseline --build /path/to/stage7/build`. Hold receiver, CPU placement and checksum settings constant.

The paired and ingress tests use [the same link runner](../../bench/LINK.md) with `--lab`. Inside a disposable Linux VM with a fresh pair of namespaces, run the following in one shell. This leaves the data inside the VM.

```bash
set -e
tx=tr-tx-$$
rx=tr-rx-$$
sudo ip netns add "$tx"
trap 'sudo ip netns del "$tx"' EXIT
sudo ip netns add "$rx"
trap 'sudo ip netns del "$rx"; sudo ip netns del "$tx"' EXIT
sudo ip -n "$tx" link add feed type veth peer name listen netns "$rx"
sudo ip -n "$tx" addr add 192.0.2.1/30 dev feed
sudo ip -n "$rx" addr add 192.0.2.2/30 dev listen
sudo ip -n "$tx" link set dev feed mtu 1500 up
sudo ip -n "$rx" link set dev listen mtu 1500 up
sudo ip netns exec "$tx" ethtool -K feed tx off
cat >build/veth-$$.json <<JSON
{"tx":{"netns":"$tx","device":"feed","ip":"192.0.2.1","bind":"copy","queue":0},
 "rx":{"netns":"$rx","device":"listen","ip":"192.0.2.2"},"bind":"copy","queue":0}
JSON
./bench/compare.py build/day.itch build/paired-$$ --lab --link build/veth-$$.json \
  --verify-rate 10000000 --limit 20000000 --latency paced --latency-rate 5000000 --rates 18000000
```

For arrival bins, replace the last command with the [ingress diagnostic](../../bench/LINK.md#check-the-offered-traffic), using the same VM adapter, `--lab` and CPUs 2 and 3. Remove `bind` and `queue` inside `tx` for the socket sender. The test links vanish when the shell exits.
