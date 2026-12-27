# TickRing

TickRing is a C++20 Nasdaq market data feed handler. It compares [batched UDP sockets](src/udp/receive.hpp) with [AF_XDP](src/xdp.cpp) on the same Linux interface. Both paths use the [same ITCH decoder and sequence tracker](include/feed/handler.hpp). A [C XDP program](src/xdp/feed.bpf.c) timestamps incoming packets at the same point for paired latency tests.

## Full-day check

The [December 30, 2019 sample](https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/) contains **268,744,780 messages** across 18 types. Handwritten tests cover all 23 types in the [ITCH 5.0 specification](https://nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQTVITCHspecification.pdf).

The [replay sender](src/replay.cpp) sent the day in **5,746,639 multicast data packets** per path. Both receivers decoded every message and reconstructed all 8,251,407,909 source bytes with zero gaps or duplicates. See [per-type counts](results/12302019.txt) and [measurement details](DESIGN.md#af_xdp-receiver).

These are Linux VM checks over virtual Ethernet. AF_XDP ran in native XDP **copy mode**. Zero-copy support, final latency and sustained drop-free rates still need a physical NIC.

## Run on Linux

Use 64-bit Linux, GCC 13 or Clang 18, CMake 3.20+, Ninja, Python 3, Bash, curl, gzip, coreutils, diffutils, iproute2 and sudo. AF_XDP also needs a BPF-capable Clang, pkg-config, libbpf and libxdp development headers and ethtool. Allow 12 GB of free disk space.

```sh
./scripts/verify-day.sh --udp
./scripts/verify-day.sh --xdp
```

Each command builds and tests the code, verifies the pinned download and replays the day and closing burst in temporary network namespaces. Logs go to `build/{udp,xdp}-{day,close}.txt`. Use the [paired benchmark](DESIGN.md#paired-measurements) to compare latency with a common clock.

For tests without downloading data, run

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```
