# TickRing

TickRing is a C++20 Nasdaq market data feed handler. The [Linux UDP receiver](src/udp.cpp) decodes ITCH 5.0 directly from reusable packet buffers, tracks message sequences and measures per-message latency. The next step is to run the [same handler](include/feed/handler.hpp) over AF_XDP and compare both paths on one physical NIC.

## Full-day check

The [December 30, 2019 sample](https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/) contains **268,744,780 messages** across 18 types. Handwritten tests cover all 23 types in the [specification](https://nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQTVITCHspecification.pdf).

The [replay sender](src/replay.cpp) sent the day in **5,746,639 multicast data packets** across a Linux virtual Ethernet link. The UDP receiver decoded every message, reconstructed all 8,251,407,909 source bytes and reported zero gaps, duplicates or socket drops. See [per-type counts](results/12302019.txt) and [development measurements](DESIGN.md#linux-udp-receiver). The final latency and drop-free rate comparison requires bare metal.

## Run on Linux

Use 64-bit Linux with GCC 13 or Clang 18, CMake 3.20+, Ninja, Python 3, Bash, curl, gzip, coreutils and diffutils. The network check uses iproute2 and sudo for two temporary network namespaces. Allow 12 GB of free disk space.

```sh
./scripts/verify-day.sh --udp --gso
```

This builds and tests the code, verifies the pinned download, then checks the full day over UDP. A separate replay measures the closing burst at exchange pace. Logs go to `build/udp-{day,close}.txt`. Omit `--gso` to disable sender segmentation, or omit both flags for offline verification.

For tests without the download, run

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```
