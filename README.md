# Nasdaq feed handler

A C++20 market data receiver for comparing tuned UDP sockets with AF_XDP. The first stage implements the shared [TotalView-ITCH 5.0](https://nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQTVITCHspecification.pdf) decoder and an offline verifier. Network replay and latency measurements come later.

## Verified on a full trading day

On [Nasdaq's December 30, 2019 sample](https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/), **268,744,780 messages** decoded and re-encoded byte for byte. The file contained 18 message types. Separate tests check every field of all 23 types in the specification. See [per-type counts](results/12302019.txt) and [design and validation](DESIGN.md).

## Reproduce on Linux

Install a C++20 compiler, CMake 3.20+, Ninja, Bash, curl, gzip, coreutils and diffutils. From the project root run

```sh
./scripts/verify-day.sh
```

This builds the verifier, runs the tests, downloads the 3.52 GB compressed sample to `data/` if absent, verifies its SHA-256, and compares the decoded totals with the saved result. Decompression streams through a pipe.

For just the tests, with no data download, run

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```
