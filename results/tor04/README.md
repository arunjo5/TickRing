# Toronto 4 replay evidence

The original sweeps compare senders on the same hosts. The final sweep uses the faster sender and compares receivers after tuning. The [analysis](../../DESIGN.md#toronto-hardware-checks) separates missed deadlines, loss before XDP and completed decodes.

Recompute the decisions from the saved endpoint output with Python 3.10+ on any machine, from the repository root.

```sh
python3 results/tor04/check.py
```

| Experiment | Raw reports | Interpretation |
| --- | --- | --- |
| Final paired sweep | [Scores](xdp-tuned.json) · [Reports](xdp-tuned.tar.gz) | 8,160 hardware RX descriptors on both paths, implicit wakeups on AF_XDP RX |
| Upper targets | [Scores](xdp-upper.json) · [Reports](xdp-upper.tar.gz) | Same setup at 26 and 27M/s, after both receivers passed 25M/s |
| Link probes | [Zero-copy TX](probe-xdp.tar.gz) · [Socket TX](probe-udp.tar.gz) | 100k records per path, no score |
| Arrival counts | [Zero-copy TX](ingress-xdp.tar.gz) · [Socket TX](ingress-udp.tar.gz) | Native XDP pass, 1 ms bins, unscored |
| Interrupted run | [Reports](xdp-day.tar.gz) | Link check failed before the first closing replay. No score |
| Zero-copy TX | [Scores](xdp-main.json) · [Reports](xdp-main.tar.gz) | Two full-day reference checks, open, close, 5M/s latency, 16–24M/s throughput |
| Socket TX | [Scores](udp-main.json) · [Reports](udp-main.tar.gz) | Same workloads on the same hosts |
| Lower socket TX targets | [Scores](udp-lower.json) · [Reports](udp-lower.tar.gz) | 12, 14 and 15M/s without per-message timestamps |
| Port counters | [Reports](counters.tar.gz) | Four unscored replays with counters read before teardown |
| TX sampling | [Socket](prof-udp.tar.gz) · [Zero-copy](prof-xdp.tar.gz) | Separate thread and interrupt-core perf reports |
| RX sampling | [Closing burst](irqprofile.tar.gz) | Both cores, explicit wakeups, zero-copy TX |
| Receiver tuning | [Reports](tune.tar.gz) | Six configurations, five unscored trials each, original settings restored last |

Each scored archive contains two host configurations, command lines, exact trial order, sender and receiver logs, latency histograms, before/after NIC and interrupt snapshots, and a summary. The configuration and command lines substitute `10.42.0.1` and `10.42.0.2` for the two data addresses. Manifests retain the original configuration hashes. Trial zero is warm-up, except for the prerequisite probe and field comparison.

The two machines built the same [initial snapshot](SHA256SUMS) based on `7442207` plus the replay changes. For the [tuned snapshot](TUNED-SHA256SUMS) we added the wakeup setting and tightened the permanent-neighbor check. Both transmitters, the UDP receiver and both BPF objects remained byte-identical. The [toolchain, tests and binary hashes](build.txt) matched across hosts. The offline checker recalculates decisions from the logs. It cannot re-run the independent field comparison without the original day and live receivers.

## Repeat on two hosts

Follow the [private link setup](../../bench/LINK.md) on both dedicated Linux servers. Replace the addresses, SSH alias, interface names and absolute paths. Set top-level `bind` to `"zero-copy"`, queue 0 and source port 18001. Set `restore_coalescing` to `true` inside both `tx` and `rx`. The runner creates a separate link file for each sender. It requires working noninteractive SSH from RX to TX on the management network.

* Both hosts used dual Xeon Silver 4210s with Intel X710-T4 ports on NUMA node 0. Each private 10 GbE port had one combined queue, 1,500 MTU, pause off, adaptive moderation off and fixed 2 µs RX / 20 µs TX timers. Both started with 2,048 RX and TX descriptors. The UDP sender used checksum offload. The zero-copy sender supplied both checksums.
* We disabled automatic NUMA balancing and stopped irqbalance on both hosts. We set the performance governor on CPUs 6 and 8 and their SMT siblings 26 and 28. The application ran on CPU 6 and IRQ service on CPU 8. Match physical topology and restore any prior settings on machines you keep.
* An initial dynamic neighbor check timed out after the opening trials. We verified each peer's MAC address through the management connection, set permanent neighbor entries on the private ports and restarted the entire sweep. The measured version accepted resolved entries after checking carrier. The current preflight additionally requires a ping reply for a permanent entry.

For the final run set the **receiver** hardware RX ring to 8,160 descriptors on the dedicated port. Keep its TX ring and both rings on the sender at 2,048. Verify queue affinity, carrier and timers again after the change. The wrapper selects implicit wakeups for zero-copy RX. Run from the repository root on the receiver.

```sh
python3 results/tor04/run.py build/link.json build/trials
```

To repeat the original sender comparison, first restore the receiver's hardware ring to 2,048 descriptors. The following command selects explicit RX wakeups, repeats arrival diagnostics for each sender, runs the paired sweeps and refines the socket sender's range.

```sh
python3 results/tor04/run.py build/link.json build/original --baseline --both-senders
```

Neither invocation changes hardware ring sizes. The command exits nonzero if any workload is rejected, including a lossy burst. Keep the failed points. A completed sweep writes `summary.json`. A setup or verification failure stops the experiment before scoring.

## Unscored diagnostics

For the [sender profiles](../../bench/LINK.md#profile-the-sender-separately) use the original link files. The receiver profile uses `perf record -a -C 6,8 --clockid mono -F 997 -e cpu-clock` on RX during separate closing replays through UDP pass and AF_XDP redirect. Each text report filters to the 50–950 ms window after the last pre-dispatch RX timer check, on that host's monotonic clock. Both bursts had gaps. Profile results never enter the scores.

For the [tuning screen](../../DESIGN.md#who-wakes-the-rx-queue) use the zero-copy sender and the same link. Each archive subdirectory records the receiver settings and binary hash. We ran the close through UDP then AF_XDP, the open in reverse order and the packed day at 24M/s through AF_XDP. Each variant changed one setting from the original baseline. The implicit variant was compiled with `XDP_USE_NEED_WAKEUP` omitted for zero-copy RX. The current receiver makes this a runtime option via `rx.wakeup` in the link file.

## Port counter diagnostic

The [observer](observe.cpp) wraps two teardown calls in separate executables. It changes neither scored binary. Build on the corresponding hosts after the normal CMake build. Run from the project root with the same fixed timers and a link file that explicitly selects zero-copy TX and RX.

```sh
# TX
mkdir -p build/observer
c++ -std=c++20 -O3 -DTX results/tor04/observe.cpp build/CMakeFiles/xdp-replay.dir/src/xdp_replay.cpp.o \
  -Wl,--wrap=xsk_socket__delete $(pkg-config --libs libxdp libbpf) -o build/observer/xdp-replay
cp build/pass.bpf.o build/observer/

# RX
mkdir -p build/observer
c++ -std=c++20 -O3 results/tor04/observe.cpp build/CMakeFiles/xdp-recv.dir/src/xdp.cpp.o \
  -Wl,--wrap=bpf_link_detach build/libitch-reference.a $(pkg-config --libs libxdp libbpf) -o build/observer/xdp-recv
cp build/feed.bpf.o build/observer/
python3 results/tor04/counters.py build/day.itch build/counters --link build/trials/xdp.json \
  --build build/observer --rates --tx-cpu 6 --rx-cpu 6
```

This diagnostic assumes a dedicated, otherwise quiet link. Inspect all port counters for extraneous traffic. A replay with unrelated unicast traffic can break the equality between port and application totals.
