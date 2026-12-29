# TickRing

TickRing is a C++20 Nasdaq market data feed handler. It compares [batched UDP sockets](src/udp/receive.hpp) with [AF_XDP](src/xdp.cpp) on the same Linux interface. Both paths use the [same ITCH decoder and sequence tracker](include/feed/handler.hpp). A [C XDP program](src/xdp/feed.bpf.c) timestamps incoming packets at the same point for paired latency tests.

## Full-day check

The [December 30, 2019 sample](https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/) contains **268,744,780 messages** across 18 types. Handwritten tests cover all 23 types in the [ITCH 5.0 specification](https://nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQTVITCHspecification.pdf).

The [replay sender](src/replay.cpp) sent **5,746,639 multicast data packets** per path. Both receivers matched an [independent decoder](src/reference.cpp) field by field and reconstructed all 8,251,407,909 source bytes with zero gaps or duplicates. See [per-type counts](results/12302019.txt) and [fault tests](DESIGN.md#independent-verification).

These are Linux VM checks over virtual Ethernet with native XDP **copy mode**. Physical latency, drop-free rates and zero-copy support remain unmeasured.

## Run on Linux

Use 64-bit Linux, GCC 13 or Clang 18, CMake 3.20+, Ninja, Python 3.10+, Bash, curl, gzip, coreutils, diffutils, iproute2, util-linux, procps and sudo. AF_XDP also needs a BPF-capable Clang, pkg-config, libbpf and libxdp development headers and ethtool. Allow 12 GB of free disk space.

```sh
./scripts/verify-day.sh --both
```

This builds and tests both paths, injects faults and replays the pinned day and closing burst in temporary network namespaces. Logs go to `build/{udp,xdp}-{day,close}.txt`.

To include the [paired latency and drop-free rate sweep](DESIGN.md#benchmark-protocol), use a new output directory on a machine with CPUs 1–3 available.

```sh
./scripts/verify-day.sh --benchmark build/trials --napi-cpu 1
```

For [two physical servers on a private link](bench/LINK.md), run the following on the receiver after setup.

```sh
./bench/compare.py build/day.itch build/trials --link build/link.json --rates 10000000 20000000 30000000
```

Both workflows retain raw counters. The summary withholds latency comparisons on loss or failed pacing. Timing runs from XDP entry to each decoded message and excludes time waiting on the NIC. [KernelLens and perf](DESIGN.md#kernel-profiling) run separately.

For tests without downloading data, run

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```
