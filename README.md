# TickRing

A C++20 Nasdaq ITCH 5.0 feed handler that compares [batched UDP](src/udp/receive.hpp) with [zero-copy AF_XDP](src/xdp.cpp). Both paths use the [same decoder and sequence tracker](include/feed/handler.hpp) on the same physical port.

## Bare-metal results

At **5 million messages/s**, AF_XDP reduced p99 latency by **43.1%** and p99.9 by **62.8%**. Timing runs from [native XDP entry](src/xdp/feed.bpf.c) to each decoded message, excluding wire and pre-XDP queueing time.

| Receiver | p50 | p99 | p99.9 | Highest passing drop-free target |
| --- | ---: | ---: | ---: | ---: |
| UDP · `recvmmsg` | 2.601 µs | 4.096 µs | 9.825 µs | 16M messages/s |
| AF_XDP · zero-copy | 1.509 µs | 2.330 µs | 3.650 µs | 16M messages/s |

Two dual-socket Xeon Platinum 8260 servers, Linux 6.8.0-163-generic, Intel X710-T4 10 GbE (`i40e`). Private MoldUDP64 unicast, one queue, polling up to eight packets at a time. We disabled automatic NUMA balancing on the receiver after [tracing millisecond delays](DESIGN.md#why-the-full-day-mattered).

Each percentile is the median of two full-day runs per path after warm-up in ABBA order. Throughput runs separately with per-message timing off and XDP detached for UDP. With balancing enabled the sender missed its pacing targets at 18M/s and during exchange-time bursts. We repeated 16M/s with balancing disabled. **Both receiver limits remain unknown.** [Raw runs and rejected trials](results/dal10/README.md).

## Correctness

In separate verification runs both paths matched an [independent decoder](src/reference.cpp) field by field on **268,744,780 messages** from [December 30, 2019](https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/). Each reconstructed all 8,251,407,909 bytes from 5,746,639 packets with zero gaps or duplicates. [Tests](tests/wire_test.cpp) cover all 23 [ITCH types](https://nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQTVITCHspecification.pdf).

## Run on Linux

Use 64-bit Linux, GCC 13 or Clang 18, CMake 3.20+, Ninja, Python 3.10+, Bash, curl, gzip, coreutils, diffutils, iproute2, util-linux, procps, sudo, BPF-capable Clang, pkg-config, libbpf and libxdp development headers, ethtool and 12 GB free disk.

```sh
./scripts/verify-day.sh --both
```

This builds, tests, injects faults and verifies both paths over virtual Ethernet. For the measured setup, [prepare the two hosts](bench/LINK.md) and repeat the final latency and 16M/s trials on the receiver with a fresh output directory.

```sh
./bench/compare.py build/day.itch build/trials --link build/link.json --tx-cpu 6 --rx-cpu 6 \
  --latency paced --latency-rate 5000000 --verify-rate 10000000 --rates 16000000
```

To check the saved scores without hardware, run `python3 results/dal10/check.py`.
