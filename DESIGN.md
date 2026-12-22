# TickRing design

## Where decoding begins

`itch::decode` consumes a span containing one [ITCH 5.0](https://nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQTVITCHspecification.pdf) payload, starting at the type byte. The [historical reader](src/verify.cpp) consumes the two-byte big-endian record length. Keeping framing separate lets both future network paths pass exactly the same input to the decoder.

The decoder checks for an empty span before reading the type. Each layout names a message and the types of its body fields in wire order. The compiler derives both the decoder's length checks and a 256-byte lookup table for replay from those layouts. A wrong length, including a trailing byte, or an unknown type returns an error before any callback. There is no attempt to find the next message by scanning arbitrary bytes.

## Choices in the decode path

| Decision | Reason and evidence |
| --- | --- |
| Call a typed receiver directly | A receiver can consume a complete message inline without a heap object, virtual dispatch or a queue. An inspection of the optimized decoder is below. The receiver owns any work it adds. |
| Use fixed-width `memcpy` loads and byte swaps | The order reference in an Add Order begins at byte 11. A typed pointer there can be misaligned. GCC emitted loads and byte-reversal instructions on ARM64. Tests also start payloads at odd addresses. |
| Read the tracking number and timestamp together | A single eight-byte load at offset 3 ends exactly at the end of the common header. Its high 16 bits are the tracking number. Its low 48 bits count nanoseconds since midnight at the exchange. This clock cannot measure local packet arrival. |
| Branch directly on Add Order and Order Delete | These two messages accounted for 231,506,565 of the 268,744,780 records on the sample day. Both use the same checked layout code as every other type. The benefit depends on the message mix. |
| Keep prices as unsigned integers | `Price4` and `Price8` preserve the exchange's implied decimal scales. Tests compare the exact integer values, including the 64-bit circuit breaker levels. |
| Copy fixed-width text into arrays | Symbols retain spaces and require no string allocation. A copied message remains valid after its input buffer is reused. A receiver retaining a message beyond the callback must store its own copy. |

These are correctness and implementation observations. Measuring the latency effect of individual choices requires controlled runs on the target hardware.

## Validation

The [field tests](tests/wire_test.cpp) use handwritten wire bytes and expected field values. This catches errors such as swapping two equal-width fields that could survive a round trip. The [bounds test](tests/bounds_test.cpp) exercises all 256 type bytes at lengths 1 through 51 and 65,535, plus empty input. It checks the replay table against independently specified lengths. Rejected messages must produce zero callbacks. Valid messages must produce exactly one.

The verifier reads 128 KiB at a time, processes complete records in place and carries only a partial final record into the next read. This removes two calls to `fread` per message. The [stream tests](tests/day_test.sh) split both a length prefix and a payload at the buffer boundary and cover truncation, misplaced events and messages after session end.

For an ordinary trading day, the verifier requires the six system events in order (`O S Q M E C`), with Start of Messages first and End of Messages last. It rebuilds each payload from named fields using a [separate writer](src/round_trip.hpp) and compares every byte. A failure reports the one-based record number and zero-based file offset. This checks wire structure and field preservation. It does not enforce business rules such as allowed trading states.

The historical file has no transport sequence numbers. A missing interior record can leave a structurally valid stream. The [reproduction script](scripts/verify-day.sh) pins the SHA-256 we computed for the compressed file, checks gzip integrity, and compares [record counts](results/12302019.txt). During replay the sender assigns a sequence number to every message.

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

## MoldUDP64 replay

The [sender](src/replay.cpp) accepts an uncompressed file and an IPv4 unicast address or multicast group. The [checker](src/check.cpp) needs the same file. Start it first and wait for `ready`. For example, in separate Linux terminals run

```sh
build/mold-check day.itch 127.0.0.1 18000
build/itch-replay day.itch 127.0.0.1 18000 --rate 1000000
```

Use `--interface LOCAL_IPV4` to select the multicast interface on each side. Both accept `--session` (ten printable bytes, default `TICKRING01`) and `--limit N` (first N records). The checker accepts `--timeout-ms` for idle timeout. The default is 30 seconds. Allow time for the sender to scan its input.

### Packetization and scheduling

The sample preserves exchange message times and order. Original network packet boundaries and arrival times are unavailable. The [packetizer](src/replay/plan.hpp) reconstructs packets deterministically using [Nasdaq's downstream format](https://www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/moldudp64.pdf). The default UDP payload cap is 1,472 bytes including the 20-byte header, leaving room in a 1,500-byte MTU for IPv4 and UDP. Set `--payload` for smaller MTUs. Fragmentation is disabled. Messages never straddle packets.

| Sender mode | Packet contents | Release deadline |
| --- | --- | --- |
| `--speed X` (default 1) | Consecutive messages with the same timestamp that fit | Exchange time since the first message divided by X |
| `--rate R` | Pack whole messages to the cap | Cumulative message count through the packet divided by R messages/s |
| `--max` | Same packing as fixed rate | Immediately |

The first mode preserves quiet periods and bursts. Fixed rate smooths the day into a repeatable load. These modes generate different packet counts. Compare receivers using identical settings. Real-time replay of the whole day takes many hours.

Before timing, both programs map the file and validate the selected records, including lengths, ITCH types, timestamp order and capacity. The scan checks the full two-byte length against the decoder's length table and reads only the common header. Every current ITCH layout fits in 255 bytes, enforced at compile time. After this check the packetizer can read just the low length byte on each iteration. Leave the file unchanged while mapped. Linux can reclaim pages under memory pressure, so the sender reports page faults. For performance work, use a resident input and check for faults.

Historical length prefixes already match MoldUDP64 message blocks. A pair of `iovec` entries describes a new header and a contiguous range of original blocks. This avoids a userspace payload copy. Linux still copies the data into the network stack. The sender prepares a bounded batch of descriptors and uses [sendmmsg](https://man7.org/linux/man-pages/man2/sendmmsg.2.html) for only those already due. On a partial return it retries the unsent suffix. `--batch` controls the upper bound, from 1 to 64.

The sender sets up descriptor pointers once and reuses the batch. With `--gso`, it can submit a run of at least four equal-length datagrams at the front of the due batch in one [UDP_SEGMENT](https://man7.org/linux/man-pages/man7/udp.7.html) call. Each segment keeps its own MoldUDP64 header. The group is capped at 65,507 bytes and never waits for additional packets. Other batches use `sendmmsg`. A segmentation error fails the run. Offload can change burst delivery on a given interface, so record `gso_calls` and `gso_packets` and use the same sender setting for both receivers.

Deadlines use a single monotonic start time. At original speed, the exchange timestamp difference is already the exact nanosecond offset. For paced runs the sender requests one nanosecond of [timer slack](https://man7.org/linux/man-pages/man2/PR_SET_TIMERSLACK.2const.html) on its thread. This limits deliberate wake-up coalescing. The kernel can still schedule the thread late. The sender sleeps through long gaps, spins in the final 250 microseconds and catches up after delays without skipping records.

The timer starts before packetization and ends after the last data send. It excludes the final control packets. Lateness compares the return time of each send call with each packet's deadline, an upper bound on kernel acceptance time for the batch. Check the tail counters as well as achieved rate. These measurements cannot tell us when a packet reached the receiver.

### Detecting loss

The [parser](include/mold/packet.hpp) validates all block boundaries, counts and sequence arithmetic before the [tracker](include/mold/sequence.hpp) sees the datagram. Data starts at sequence 1 and advances by message count. At one-second intervals, heartbeats advertise the next expected sequence. Three end markers repeat the final sequence with count 0xffff.

The tracker records missing ranges on a forward jump. Late arrivals fill holes, so duplicates and recovered messages are counted separately. Only the exceptional path allocates, with memory proportional to the number of unresolved ranges. Any gap disqualifies a run even if it heals. A wrong session cannot move the expected sequence. There is no retransmission.

The checker compares length-prefixed payloads to the mapped source in order. After the first failure it continues sequence accounting and reports the verified prefix. The known record count exposes a missing tail even if every end marker was lost. The checker requires an end marker and drains repeats for 20 ms. The [namespace test](scripts/replay-netns.sh) also compares both endpoints' packet and control totals. The [integration tests](tests/replay_test.py) use an independent Python UDP peer to inject loss, duplication, corruption and premature termination.

### Development observations

These development checks used a Lima ARM64 VM on an Apple M5 Pro, 4 vCPUs, 12 GiB RAM, Ubuntu 24.04.5, Linux 6.8.0-147-generic, GCC 13.3 Release (`-O3 -DNDEBUG`). IPv4 multicast crossed a veth pair between network namespaces with MTU 1,500 and XDP disabled. The sender ran on CPU 2 and the checker on CPU 3. Run `TX_CPU=2 RX_CPU=3 ./scripts/verify-day.sh --network` to generate fresh logs. Append `--gso` for segmentation.

#### Initial replay tuning

- **Receive queue.** At a requested 5,000,000 messages/s, the first run reported 234 UDP receive-buffer errors and 11,078 missing messages. The kernel had limited the socket to 425,984 bytes. The privileged checker now requests a larger buffer on that socket alone, with a standard unprivileged fallback. With 33,554,432 bytes reported by Linux, all 5,746,639 data packets and 268,744,780 messages arrived in order. A deeper queue can add delay. This checks delivery only.
- **Batch size.** The busiest whole second by ITCH timestamp, starting at 16:00:00, contained 1,013,496 messages. At original speed, alternating batch limits 1, 32, 32, 1, 1, 32 produced identical 1,010,803-packet streams. All three single-packet runs finished over 100 ms behind schedule. All three batched runs finished within 10 µs of schedule, with some individual sends still over 100 µs late. This motivated the default of 32. Repeat with the closing slice from the verification script and `sudo TX_CPU=2 RX_CPU=3 ./scripts/replay-netns.sh close.itch --speed 1 --batch N`.
- **Scheduling.** In one early full-day run the worst packet was over 190 ms late despite reaching the average rate. Keep the timing counters with the results and reject late workloads when comparing receiver latency.

#### Full-day CPU work

The [probe](bench/hot_path.cpp) times one pass over the resident sample on CPU 2 after an untimed warmup. It requires the compiler to materialize each complete decoded message or packet descriptor. Decode includes reading the record lengths. Packet construction includes deadline arithmetic without sleeping or sending. The timed loops exclude decompression, file reads and round-trip verification. All passes reported zero major faults.

| Work over 268,744,780 messages | Original | Optimized | Elapsed time saved |
| --- | ---: | ---: | ---: |
| Decode into typed messages | 1.299 s | 1.064 s | 18% |
| Validate replay input | 1.307 s | 0.571 s | 56% |
| Construct packets at exchange timestamps | 0.664 s | 0.537 s | 19% |
| Pack packets to the payload cap | 0.556 s | 0.550 s | Inconclusive |

Each cell is the median of four full-day runs per version. We ran the original Stage 2 code and the optimized code in A B B A order twice, keeping all runs. These are elapsed times for separate passes. They cannot establish packet arrival latency. To compare two source trees, build the same probe against each tree's `include` and `src` directories. For the current tree, start from a Release build and the verified sample.

```sh
gzip -dc data/12302019.NASDAQ_ITCH50.gz > build/day.itch
cmake --build build --target hot-path
for mode in decode inspect timed packed; do
    taskset -c 2 build/hot-path build/day.itch "$mode"
done
```

Separately, the buffered verifier reduced mean full-day time from 5.510 s to 3.176 s on CPU 0. Both binaries used the original decoder and the same cached file in A B B A order. This includes reading stdin and comparing every reconstructed payload. Both produced the reference counts.

#### Replay under bursts

We ran the original sender, the updated sender and the updated sender with `--gso` in forward then reverse order twice per workload. The checker, CPU pinning, batch limit of 32 and input were identical. All 48 runs passed byte and sequence checks. Counts below are **median data packets whose send call returned over 100 µs late** at `--speed 1`. Fractional counts arise from averaging the middle two runs.

| Exchange time | Packets | Original | Updated | Updated with GSO |
| --- | ---: | ---: | ---: | ---: |
| 11:00:00 for 2 s | 60,889 | 1,485 | 16.5 | 22 |
| 09:30:00 for 1 s | 349,242 | 943 | 1,125 | 386 |
| 16:00:00 for 1 s | 1,010,803 | 63,766 | 72,423.5 | 1,295 |

The longer spin window and tighter wakeups cost CPU. At 11:00 the median sender process used 1.740 CPU seconds, up from 0.557, including startup. Without GSO the median 100 µs tail worsened at both open and close. The closing GSO runs ranged from 783 to 3,204 late packets. Four segments gave a lower median in a small closing-burst sweep of minimum group sizes 2, 4 and 8. Retest that choice on the target NIC.

The fourth workload used `--max --limit 20000000` on the full file. Median throughput was 45.41, 45.47 and 45.72 million messages/s respectively. That short run shows little change. It does not establish a sustained ceiling. In separate full-day checks at `--rate 5000000` both updated configurations matched every source byte. Only 63 of 5,746,639 packets used segmentation in that paced GSO run.

For the same three slices, use GNU `dd` on the uncompressed sample and run each with and without `--gso`.

```sh
dd if=build/day.itch of=build/regular.itch bs=1M skip=2900020028B count=1869636B
dd if=build/day.itch of=build/open.itch bs=1M skip=226690229B count=19832900B
dd if=build/day.itch of=build/close.itch bs=1M skip=8181969927B count=22354929B
sudo env TX_CPU=2 RX_CPU=3 ./scripts/replay-netns.sh build/close.itch --speed 1 --gso
```

**Remaining constraint.** In separate closing-burst sender profiles (`perf record -e cpu-clock -F 997`), the leading kernel symbol was `__wake_up_sync_key` with 12.40% of samples without GSO and 11.01% with GSO. Profiling itself disturbed pacing, so those runs are excluded from the tables. Kernel wakeups and VM scheduling still limit how precisely this sender can reproduce bursts. Measure actual packet arrival, decode latency and sustained drop-free rate on bare metal.
