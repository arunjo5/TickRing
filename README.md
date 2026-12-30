# TickRing

A C++20 Nasdaq ITCH 5.0 feed handler with [batched UDP](src/udp/receive.hpp) and [zero-copy AF_XDP](src/xdp.cpp) receivers. Both use the same [decoder and loss tracker](include/feed/handler.hpp). A separate [AF_XDP replay engine](src/xdp_replay.cpp) sends real order flow in MoldUDP64 frames.

## Bare-metal results

At **5 million messages/s**, AF_XDP reduced p99 latency by **47.1%** and p99.9 by **59.0%**. Both receivers passed **26M messages/s** without drops. During the opening second, AF_XDP reduced p99.9 by **82.4%**.

| Workload | Receiver | p50 | p99 | p99.9 |
| --- | --- | ---: | ---: | ---: |
| Full day at 5M/s | UDP · `recvmmsg` | 3.309 µs | 5.223 µs | 11.507 µs |
| | AF_XDP · zero-copy | 1.785 µs | 2.761 µs | 4.717 µs |
| Opening second at exchange time | UDP · `recvmmsg` | 5.876 µs | 11.743 µs | 26.673 µs |
| | AF_XDP · zero-copy | 1.123 µs | 3.473 µs | 4.702 µs |

At the close, AF_XDP received all **1,010,803 data packets** in each run. UDP missed 308,337 and 304,280 messages in the two measured runs. We withhold the paired latency comparison for that burst.

Two dual-socket Xeon Silver 4210 servers, Linux 6.8.0-163-generic, Intel X710-T4 10 GbE (`i40e`), private unicast, native zero-copy TX. Same RX port, queue, cores and polling batch of eight. AF_XDP used [implicit RX wakeups](DESIGN.md#who-wakes-the-rx-queue). Times run from [native XDP entry](src/xdp/feed.bpf.c) to each decode, excluding wire and pre-XDP queueing. Each percentile is the median of two trials after warm-up in mirrored order.

Throughput runs separately with per-message timing off and XDP detached on UDP RX. The socket sender passed up to 12M/s. The zero-copy sender narrowly passed 26M/s, with up to 0.998% of completions observed over 100 µs late. At 27M/s both receivers still decoded every message, but the sender exceeded the 1% limit. **Both receiver ceilings remain open.** [Raw runs](results/tor04/README.md) · [Method and profiles](DESIGN.md#toronto-hardware-checks) · [Dallas baseline](results/dal10/README.md).

## Correctness

Both receivers matched an [independent decoder](src/reference.cpp) field by field on all **268,744,780 messages** from [December 30, 2019](https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/). Each reconstructed 8,251,407,909 bytes from 5,746,639 packed data packets with zero gaps or duplicates. [Tests](tests/wire_test.cpp) cover all 23 [ITCH types](https://nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQTVITCHspecification.pdf).

## Run on Linux

Use 64-bit Linux, GCC 13 or Clang 18, CMake 3.20+, Ninja, Python 3.10+, Bash, curl, gzip, coreutils, diffutils, iproute2, util-linux, procps, sudo, BPF-capable Clang, pkg-config, libbpf and libxdp development headers, ethtool, iputils-ping and 12 GB free disk.

Run `./scripts/verify-day.sh --both` to build, inject faults and verify the day over virtual Ethernet. To repeat the hardware comparison, [prepare the two hosts](results/tor04/README.md#repeat-on-two-hosts) and run on the receiver.

```sh
python3 results/tor04/run.py build/link.json build/trials
```

A rejected workload returns nonzero and stays in the logs. Recheck the published scores offline with `python3 results/tor04/check.py`.
