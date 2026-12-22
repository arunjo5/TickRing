# TickRing

TickRing is a C++20 Nasdaq market data feed handler. The goal is to compare tuned UDP sockets with AF_XDP on the same NIC. The shared [ITCH 5.0 decoder](include/itch/decode.hpp) and [MoldUDP64 replay sender](src/replay.cpp) are working. The current receiver checks replay correctness. The two low-latency receive paths and bare-metal benchmarks come later.

## Full-day check

[December 30, 2019](https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/) contained **268,744,780 messages** across 18 types. Each decoded message re-encoded byte for byte. Handwritten tests cover all 23 types in the [specification](https://nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQTVITCHspecification.pdf).

The same day crossed an isolated Linux virtual Ethernet link in **5,746,639 multicast data packets**. The checker reproduced the original 8,251,407,909 bytes with zero gaps, duplicates or malformed packets. A second run exercised the market close at the original exchange pace. See [per-type counts](results/12302019.txt) and [method and limitations](DESIGN.md).

## Run on Linux

Use GCC 13 or Clang 18, CMake 3.20+, Ninja, Python 3, Bash, curl, gzip, coreutils and diffutils. The network test uses iproute2 and sudo for two temporary network namespaces. Allow 12 GB of free disk space for the compressed sample and temporary uncompressed file.

```sh
./scripts/verify-day.sh --network
```

The script builds, runs the tests, downloads and verifies the pinned sample, then runs both replays. It saves sender and checker output in `build/network-{day,close}.txt`. Append `--gso` to try Linux UDP segmentation on eligible bursts. Omit both flags for offline verification only.

For tests without the download, run

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```
