# Feed handler design

## Where decoding begins

`itch::decode` consumes a span containing one [ITCH 5.0](https://nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQTVITCHspecification.pdf) payload, starting at the type byte. The [historical reader](src/verify.cpp) consumes the two-byte big-endian record length. Keeping framing separate lets both future network paths pass exactly the same input to the decoder.

The decoder checks for an empty span before reading the type. Each switch arm names a message and the types of its body fields in wire order. The same list gives the exact payload length and the order of the reads. A wrong length, including a trailing byte, or an unknown type returns an error before any callback. There is no attempt to find the next message by scanning arbitrary bytes.

## Choices in the decode path

| Decision | Reason and evidence |
| --- | --- |
| Call a typed receiver directly | A receiver can consume a complete message inline without a heap object, virtual dispatch or a queue. An inspection of the optimized decoder is below. The receiver owns any work it adds. |
| Use fixed-width `memcpy` loads and byte swaps | The order reference in an Add Order begins at byte 11. A typed pointer there can be misaligned. GCC emitted loads and byte-reversal instructions on ARM64. Tests also start payloads at odd addresses. |
| Read the timestamp as 16 high bits and 32 low bits | An eight-byte load at offset 5 would extend past a 12-byte System Event. The split read touches exactly six bytes. The resulting integer counts nanoseconds since midnight at the exchange. It cannot measure local packet arrival. |
| Keep prices as unsigned integers | `Price4` and `Price8` preserve the exchange's implied decimal scales. Tests compare the exact integer values, including the 64-bit circuit breaker levels. |
| Copy fixed-width text into arrays | Symbols retain spaces and require no string allocation. A copied message remains valid after its input buffer is reused. A receiver retaining a message beyond the callback must store its own copy. |

These are correctness and implementation observations. Measuring the latency effect of individual choices requires controlled runs on the target hardware.

## Validation

The [field tests](tests/wire_test.cpp) use handwritten wire bytes and expected field values. This catches errors such as swapping two equal-width fields that could survive a round trip. The [bounds test](tests/bounds_test.cpp) exercises all 256 type bytes at lengths 1 through 51 and 65,535, plus empty input. Rejected messages must produce zero callbacks. Valid messages must produce exactly one. The [stream tests](tests/day_test.sh) cover partial records, misplaced events and messages after session end.

For an ordinary trading day, the verifier requires the six system events in order (`O S Q M E C`), with Start of Messages first and End of Messages last. It rebuilds each payload from named fields using a [separate writer](src/round_trip.hpp) and compares every byte. A failure reports the one-based record number and zero-based file offset. This checks wire structure and field preservation. It does not enforce business rules such as allowed trading states.

The historical file has no transport sequence numbers. A missing interior record can leave a structurally valid stream. The [reproduction script](scripts/verify-day.sh) pins the SHA-256 we computed for the compressed file, checks gzip integrity, and compares [record counts](results/12302019.txt). Network loss detection will require MoldUDP64 sequence tracking.

The December 30, 2019 sample contained 8,251,407,909 uncompressed bytes across 268,744,780 messages. It lacked types `W`, `h`, `B`, `N` and `O`. The field tests cover those separately. The full file passed on Ubuntu 24.04.5 ARM64, kernel 6.8.0-147-generic, in a Lima VM with GCC 13.3. Release tests also passed with Clang 18.1.3.

### Recheck memory safety

```sh
cmake -S . -B build-sanitize -G Ninja -DCMAKE_BUILD_TYPE=Debug \\
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all -Werror"
cmake --build build-sanitize
ctest --test-dir build-sanitize --output-on-failure
```

### Inspect the generated code

An external sink forces the compiler to materialize every field. In this GCC build the only unresolved symbols were the typed sinks and stack protection. There were no allocator or out-of-line copy calls. In the Add Order branch, `ldur` reads the unaligned order reference and `rev` swaps its bytes.

```sh
mkdir -p build
g++ -std=c++20 -O3 -Iinclude -x c++ -c -o build/probe.o - <<'CPP'
#include "itch/decode.hpp"
template<class T> void consume(const T&) noexcept;
itch::Error probe(std::span<const std::byte> bytes) {
    return itch::decode(bytes, [](const auto& message) { consume(message); });
}
CPP
nm -uC build/probe.o
objdump -drC build/probe.o
```
