# TickRing design

The [Toronto comparison](#toronto-hardware-checks) tests a zero-copy replay engine against the socket sender. The [Dallas comparison](#dallas-hardware-checks) established the socket baseline. Both use native XDP on 10 GbE. VM experiments below document development decisions.

## Where decoding begins

`itch::decode` consumes a span containing one [ITCH 5.0](https://nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQTVITCHspecification.pdf) payload, starting at the type byte. The [historical reader](src/verify.cpp) consumes the two-byte big-endian record length. Keeping framing separate lets both network paths pass exactly the same input to the decoder.

The decoder checks for an empty span before reading the type. Each layout names a message and the types of its body fields in wire order. The compiler derives both the decoder's length checks and a 256-byte lookup table for replay from those layouts. A wrong length, including a trailing byte, or an unknown type returns an error before any callback. There is no attempt to find the next message by scanning arbitrary bytes.

## Choices in the decode path

| Decision | Reason and evidence |
| --- | --- |
| Call a typed receiver directly | A receiver can consume a complete message inline without a heap object, virtual dispatch or a queue. An inspection of the optimized decoder is below. The receiver owns any work it adds. |
| Use fixed-width `memcpy` loads and byte swaps | The order reference in an Add Order begins at byte 11. A typed pointer there can be misaligned. GCC emitted loads and byte-reversal instructions on ARM64. Tests also start payloads at odd addresses. |
| Read the tracking number and timestamp together | A single eight-byte load at offset 3 ends exactly at the end of the common header. Its high 16 bits are the tracking number. Its low 48 bits count nanoseconds since midnight at the exchange. This clock cannot measure local packet arrival. |
| Branch directly on Add Order and Order Delete | These two messages accounted for 231,506,565 of the 268,744,780 records on the sample day. Both use the same checked layout code as every other type. Moving the remaining switch to a helper lets GCC inline both checks in the [hot loop](#handler-cpu-cost). The benefit depends on the message mix. |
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
cmake -S . -B build-sanitize -G Ninja -DCMAKE_BUILD_TYPE=Debug \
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

## Independent verification

Run `./scripts/verify-day.sh --both` on Linux with the [AF_XDP dependencies](#af_xdp-receiver). It builds both receivers, runs the tests, checks the pinned download and replays one decompressed file through each path. Both runs use multicast over private veth links, software checksums, a 1,472-byte UDP payload limit and the same input order. The full day runs at a requested five million messages/s. The one-second closing slice uses exchange timestamps. Set `TX_CPU` and `RX_CPU` to pin the sender and receiver.

### What counts as a match

Both receivers share the fast decoder. Agreement between them alone would miss a common decoding error. In `--verify` mode the [second decoder](src/reference.cpp) reads the original file, while the fast decoder reads the network packet. The reference uses the ITCH specification's literal sizes and offsets, assembles unsigned integers one byte at a time and initializes fields by name. It shares only the [host value types](include/itch/messages.hpp) with the production decoder. It has its own file framing and timestamp checks. It does not use the production size table, cursor, header loads or packetizer.

Before binding, the receiver checks the selected reference prefix, including timestamp order. For each delivered sequence the [verification callback](src/receive/sinks.hpp) checks the file length prefix and exact payload bytes, compares the independently decoded type and every named field, then reconstructs the wire bytes. C++ member equality ignores object padding and includes every byte of fixed-width text. Verification stores one reference message at a time. Latency and throughput runs never map the reference or invoke this decoder.

`reference_messages` and `matched_prefix_bytes` stop at the first disagreement. A failed prefix reports a one-based `reference_first_unmatched` and a `reference_error`. The handler keeps accounting for subsequent packets. A completely matched prefix can still fail the session, for example when the handler suppressed a duplicate. The script requires both paths to cover the entire file and compares their verified counts, data packet totals and type counts.

### Fault coverage

An [independent Python sender](tests/xdp_test.py) sends the same five messages in three data packets to each receiver. These messages cover the five types absent from the pinned day (`W`, `h`, `N`, `B`, `O`). Each case checks exact counters and process status.

| Input | Expected outcome |
| --- | --- |
| All three packets in order | All five records and 130 bytes match |
| Drop the middle packet | One gap, two missing, first unmatched sequence 3 |
| Repeat the middle packet | Two duplicates, all five unique records match, run fails |
| Deliver the last packet before the middle | Two late arrivals, zero unresolved holes, two undelivered messages, no published percentiles |
| Lose the tail and every end marker | One missing message and incomplete reference at sequence 5 |
| Flip one match-number bit in the middle packet | Valid framing and no gaps, payload mismatch at sequence 4 |

The [live tests](tests/xdp_test.py) also pause each consumer and overflow a small receive queue. With one message per datagram, the sequence deficit must equal the UDP socket drop count or the AF_XDP ring-full count. A subsequent good packet exposes socket drops that would otherwise lack a reporting opportunity. A separate stale-checksum fixture flips a bit after constructing the UDP checksum. It must leave one hole and one checksum error in the appropriate path. An end marker with a sequence below the known final sequence now fails validation before closing the tracker, so later data is still counted.

The [handler test](tests/handler_test.cpp) enumerates 65,536 four-packet histories followed by an end marker. At each step it compares the range tracker against an independent bitmap and checks every delivered span and sequence. The [decoder tests](tests/bounds_test.cpp) also flip each of the 5,368 non-type bits across one record of each layout. Each flip must change the reference value, and both decoders must still agree. A [negative control](tests/reference_test.cpp) swaps the two order references in a decoded Replace while keeping the packet bytes intact. The verifier must reject the fields and retain the original error on retry.

### Verification cost and limits

Development checks used the 4-vCPU, 12 GiB ARM64 Lima VM on an Apple M5 Pro, Ubuntu 24.04.5, Linux 6.8.0-155-generic and GCC 13.3 Release. Both paths used multicast veth with MTU 1,500, sender batch 32 on CPU 2 and polling batch eight on CPU 3. UDP used no XDP for verification. AF_XDP used native XDP on queue 0 in copy mode.

| Verified independently on each path | Data packets | Messages | Matching file bytes |
| --- | ---: | ---: | ---: |
| Full day at a requested 5 million messages/s | 5,746,639 | 268,744,780 | 8,251,407,909 |
| 16:00:00 at exchange speed | 1,010,803 | 1,013,496 | 22,354,929 |

Both receivers also verified the entire day at a requested 20 million messages/s. The UDP run at five million messages/s incurred one major receiver fault. Both closing verification runs exceeded the benchmark lateness allowance. These checks establish correctness only.

Separate per-process `perf record -e cpu-clock -F 997` profiles replayed the first 50 million messages at 20 million/s in verification mode, the same prefix unpaced in throughput mode, and the closing burst at exchange speed in latency mode. The reference routines accounted for 436 of 3,017 UDP samples and 432 of 3,004 AF_XDP samples in verification, including startup. They appeared in zero of 4,563 throughput and latency samples combined. In each optimized receiver, `objdump -dC` showed all 23 calls to `reference::decode` inside verification code. During the closing profiles, UDP spent 19.75% of samples in `el0_svc` and 14.84% in `recvmmsg`. Two vDSO instructions accounted for 86.37% of AF_XDP samples while polling and reading the clock.

For a regression check against `6e935cf`, we disabled verification and ran the full day with `--max` in A B B A build order, reversing path order on each pass. The sender binary and XDP instruction sections matched byte for byte between builds. One low AF_XDP result prompted a second A B B A run on that path. The table includes all trials in millions of completed messages/s with zero drops or major faults.

| Path | Stage 4 runs | Stage 5 runs | Stage 4 median | Stage 5 median |
| --- | --- | --- | ---: | ---: |
| UDP | 39.60, 39.92 | 39.56, 40.34 | 39.76 | 39.95 |
| AF_XDP | 59.62, 58.56, 56.63, 58.37 | 59.46, 51.65, 56.27, 58.38 | 58.47 | 57.32 |

The AF_XDP median fell. The slowest trial also had the slowest sender rate, 189,048,240 empty polls and no backlog at final send return. These VM observations leave the receiver ceiling unresolved. In separate closing latency checks with threaded NAPI on CPU 1 and the common XDP clock, all 16 runs decoded every message, but four Stage 4 and five Stage 5 runs missed the pacing budget. We draw no tail latency conclusion from those runs.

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

Before timing, both programs map the file and validate the selected records, including lengths, ITCH types, timestamp order and capacity. The scan checks the full two-byte length against the decoder's length table and reads only the common header. Every current ITCH layout fits in 255 bytes, enforced at compile time. After this check the exchange-time packetizer can read just the low length byte on each iteration. Leave the file unchanged while mapped. Linux can reclaim pages under memory pressure, so the sender reports page faults. For performance work, use a resident input and check for faults.

For `--rate` and `--max`, validation also builds a compact packet plan. Each entry stores two 16-bit values, the byte length of a contiguous group of blocks and its message count. The cap bounds both. The sample day uses 5,746,639 entries, or 22,986,556 bytes before vector spare capacity. The sender advances a pointer by that length and a sequence by that count. It computes the fixed-rate deadline from the cumulative count. Exchange-time replay still groups on demand because it can require almost one packet per record.

Historical length prefixes already match MoldUDP64 message blocks. A pair of `iovec` entries describes a new header and a contiguous range of original blocks. This avoids a userspace payload copy. Linux still copies the data into the network stack. The sender prepares a bounded batch of descriptors and uses [sendmmsg](https://man7.org/linux/man-pages/man2/sendmmsg.2.html) for only those already due. On a partial return it retries the unsent suffix. `--batch` controls the upper bound, from 1 to 64.

The sender sets up descriptor pointers once and reuses the batch. With `--gso`, it can submit a run of at least four equal-length datagrams at the front of the due batch in one [UDP_SEGMENT](https://man7.org/linux/man-pages/man7/udp.7.html) call. Each segment keeps its own MoldUDP64 header. The group is capped at 65,507 bytes and never waits for additional packets. Other batches use `sendmmsg`. A segmentation error fails the run. Offload can change burst delivery on a given interface, so record `gso_calls` and `gso_packets` and use the same sender setting for both receivers.

Deadlines use a single monotonic start time. At original speed, the exchange timestamp difference is already the exact nanosecond offset. For paced runs the sender requests one nanosecond of [timer slack](https://man7.org/linux/man-pages/man2/PR_SET_TIMERSLACK.2const.html) on its thread. This limits deliberate wake-up coalescing. The kernel can still schedule the thread late. The sender sleeps through long gaps, spins in the final 250 microseconds and catches up after delays without skipping records.

The timer starts after validation and any packed plan construction, before preparing the first send batch. It ends after the last data send. It excludes the final control packets. Lateness compares the return time of each send call with each packet's deadline, an upper bound on kernel acceptance time for the batch. Check the tail counters as well as achieved rate. These measurements cannot tell us when a packet reached the receiver.

The benchmark runners use `--wait-start`. One VM trial took 32.19 s to prepare a 12M-message prefix, longer than the receiver's 30 s idle timeout. The sender now finishes inspection and connects before announcing `prepared`. The coordinator starts the receiver, checks readiness and writes a complete `go` line. EOF or any other line cancels the replay. This keeps setup outside the idle deadline without extending any pacing budget.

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

Each cell is the median of four full-day runs per version. We ran the original Stage 2 code and the optimized code in A B B A order twice, keeping all runs. These are elapsed times for separate passes. They cannot establish packet arrival latency. To compare two source trees, build the same probe against each tree's `include` and `src` directories. Those results predate the Stage 4 packet plan. In the current probe, `packed` times consuming a prepared plan. Start from a Release build and the verified sample.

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

## Linux UDP receiver

The [receiver](src/udp/receive.hpp) needs a destination address, a port and the expected number of messages. For example, run these in separate terminals after extracting `build/day.itch` as above. Wait for `ready` before starting the sender.

```sh
taskset -c 3 build/udp-recv 127.0.0.1 18000 --expect 268744780
taskset -c 2 build/itch-replay build/day.itch 127.0.0.1 18000 --rate 5000000
```

Use the same `--session` and multicast `--interface` conventions as the checker. With a sender limit, set `--expect` to that limit. An independent expected count catches a missing tail even if all three end markers disappear. The default idle timeout is 30 seconds, adjustable with `--timeout-ms`.

### Receive path

One thread owns one socket, the sequence tracker and the decoded output. Reordering work across threads would require synchronization to preserve this stream's order. The [shared handler](include/feed/handler.hpp) validates every ITCH type and length during the Mold framing pass, before publishing any part of a datagram. The second pass decodes messages from the original buffers. The synchronous consumer gets the typed message, its payload span and sequence number. The handler records counts by type. In-order traffic requires no user-space queue or per-message allocation.

- **Batching.** [recvmmsg](https://man7.org/linux/man-pages/man2/recvmmsg.2.html) receives into preallocated slots. The default `--wait spin --batch 8` polls with `MSG_DONTWAIT` on a dedicated core. `--wait block` sleeps for the first packet and drains immediately available packets with `MSG_WAITFORONE`. Neither waits to fill a batch. The cap ranges from 1 to 64. Blocking uses the socket timeout to avoid the partial-batch timeout issue documented for `recvmmsg`.
- **Loss.** The default socket buffer request is 16 MiB. Use `--rcvbuf` to change it in bytes. The receiver prints the effective size. [SO_RXQ_OVFL](https://man7.org/linux/man-pages/man7/socket.7.html) reports cumulative socket drops on subsequent deliveries. It cannot expose an entirely lost tail. Sequence gaps, delayed or duplicate messages, wrong sessions, incorrect counts, missing end markers, socket drops and truncated payloads or control data all invalidate a run. The namespace script also reconciles control totals. The handler keeps decoding after a forward jump. It skips repeated or late records and decodes any fresh suffix of an overlap. For example, packets covering 1–3 and 3–5 publish 1–5 once and fail the run for duplicate 3. `missing` counts unresolved wire holes including a missing tail. `undelivered` counts expected messages that never reached the decoder, including late arrivals discarded after a gap healed.
- **Slot reuse.** Each slot has 1,472 payload bytes and aligned ancillary storage for both drop and timestamp records. The kernel writes the used control length back into the message header. Restoring its capacity after every receive prevents a previous short entry from truncating later metadata. The [loopback tests](tests/udp_test.py) include a 1,473-byte packet whose first 1,472 bytes alone would pass every format check.

### Three separate runs

| Receiver arguments | Work performed |
| --- | --- |
| `--verify FILE` | Compare the first N reference records by sequence, length, bytes and independently decoded fields. Reconstruct each decoded payload. The reference is mapped and checked before bind. |
| No extra flags | Materialize every field using the same compiler barrier as the CPU probe. No reference input or per-message timestamp reads. |
| `--latency` | Materialize every field, then read the clock for each decoded message before updating type counts. The receiver stores one 64-bit interval per expected message in memory allocated before bind. |

Latency starts at the Linux software receive timestamp delivered via [SO_TIMESTAMPING_NEW](https://docs.kernel.org/networking/timestamping.html) and ends at `CLOCK_REALTIME` in the typed callback. All messages in a datagram share the arrival timestamp. Later messages include time spent decoding and instrumenting earlier ones. The receiver selects exact nearest ranks after the drain. Each selection reuses the previous partition, so p99.9 scans only the upper 1% plus the previous rank. Keeping that rank handles coincident percentiles on short inputs. A [deterministic clock test](tests/latency_test.cpp) checks ranks on either side of the 100 and 1,000 sample boundaries. `p999_ns` denotes p99.9. Missing or negative intervals and failed feed checks suppress percentiles. Clock adjustments can distort a run. Segmented packets can share software timestamps. These timestamps describe the standalone socket path. Use the [paired measurements](#paired-measurements) for a common arrival clock.

The namespace harness measures completed throughput from sender start through the later of the last data send return and completion of the receive batch containing the last decoded message. Both processes share the same monotonic clock. `drain_ns` reports the additional time after the send. The 20 ms end-marker drain is outside that interval. `receiver_cpu_us` covers socket setup, waiting for the sender, receipt and the end-marker drain.

### UDP development measurements

These runs used the same Apple M5 Pro Lima VM, 4 ARM64 vCPUs, 12 GiB, Ubuntu 24.04.5, Linux 6.8.0-147-generic and GCC 13.3 Release. IPv4 multicast crossed a veth pair at MTU 1,500, XDP off, sender on CPU 2 and receiver on CPU 3. Linux reported a 33,554,432-byte socket buffer. The sender used a batch cap of 32. Each of the following 48 trials passed the sequence and drop checks with zero major faults.

The table gives **p50 / p99 / p99.9 in microseconds**, taking the median of each percentile over four runs per configuration. The [benchmark script](bench/udp.sh) runs configurations in forward and reverse order. We ran it twice. The timestamped slices used `--speed 1 --gso` and the same packet boundaries across configurations.

| Exchange window | Blocking, 1 | Blocking, 8 | Polling, 8 |
| --- | ---: | ---: | ---: |
| 11:00:00 for 2 s | 9.666 / 18.250 / 27.333 | 9.833 / 19.041 / 52.208 | 0.625 / 2.333 / 12.771 |
| 09:30:00 for 1 s | 6.230 / 14.458 / 22.583 | 6.292 / 15.688 / 914.677 | 0.666 / 2.062 / 12.708 |
| 16:00:00 for 1 s | 6.146 / 18.146 / 35.125 | 5.917 / 17.271 / 29.791 | 0.667 / 7.583 / 15.521 |

Polling reduced latency at a cost. At 11:00 the median receiver CPU time rose from 0.113 s for blocking with one slot to 2.041 s for polling with eight. At the close the sender still returned over 100 µs late for a median 1,132 of 1,010,803 data packets with polling. The VM could reproduce the average rate but missed individual deadlines. The opening p99.9 with blocking and eight slots ranged from 18.625 to 1,849.811 µs across the four runs. These results include scheduling noise.

An earlier sweep tested polling caps of 1, 4, 8, 16, 32 and 64. In a follow-up with four closing runs each at 4, 8, 16 and 32, the median p99 values were 7.646, 7.084, 7.792 and 10.042 µs. Eight also had the lowest median p99.9. Larger batches can delay the first callback while the kernel copies more queued packets. Retune this limit on the physical NIC.

The fourth workload used `--max --limit 20000000` with timestamps and segmentation disabled. Median completed rates for the three columns were 59.70, 47.69 and 47.25 million messages/s. Polling prioritized latency at the expense of packed throughput on this virtual link.

Over six full-day `--max` runs, blocking with one slot completed a median **63.85 million messages/s** versus **46.23 million messages/s** polling with eight. Each configuration ran three times without drops. The sender's achieved rate changed with receiver settings, and both endpoints share the virtual link. This measures the combined system. Determining the receiver's sustained ceiling requires an independently verified offered load on physical hardware.

To force loss, we repeated the 20-million-message replay with `RX_RCVBUF=4096` and the default polling receiver. The run failed as intended. The socket and namespace both reported 1,132 dropped packets. The tracker found 130 gaps totaling 50,118 messages, exactly the difference between sent and decoded totals.

A separate `perf record -e cpu-clock -F 997` profile of the polling receiver during the closing burst found 3,663,672 empty polls in throughput mode. The leading symbols were `el0_svc` (20.83% of CPU samples) and libc `recvmmsg` (16.30%). System call overhead and waiting for more packets dominate that profile. Profile runs were excluded from the timing table.

Reproduce the comparisons from the same uncompressed `build/day.itch`. The short trials use CPUs 2 and 3 by default. The following commands preserve each endpoint's raw output.

```sh
for pass in 1 2; do
    ./bench/udp.sh build/day.itch > "build/udp-trials-$pass.txt" || exit 1
done
for config in spin:8 block:1 block:1 spin:8 spin:8 block:1; do
    sudo env TX_CPU=2 RX_CPU=3 RX_MODE=throughput RX_EXPECT=268744780 \
        RX_WAIT="${config%:*}" RX_BATCH="${config#*:}" \
        ./scripts/replay-netns.sh build/day.itch --max || exit 1
done > build/udp-full.txt
```

## AF_XDP receiver

On Ubuntu 24.04 install `clang libxdp-dev libbpf-dev pkg-config ethtool` alongside the normal build tools. The XDP target is opt-in. The [loader](src/xdp/program.hpp) locates `feed.bpf.o` beside the executable. The privileged test uses only temporary network namespaces.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DTICKRING_XDP=ON
cmake --build build
ctest --test-dir build --output-on-failure
sudo python3 tests/xdp_test.py build
TX_CPU=2 RX_CPU=3 ./scripts/verify-day.sh --xdp
```

For a separate sender, the receiver syntax is `sudo taskset -c 3 build/xdp-recv DEVICE GROUP PORT --expect N --queue 0`. Supply the multicast group's local interface address via `--interface` if needed. The selected RX queue must receive the entire feed. Configure steering on a dedicated test NIC before the run. The program leaves other queues alone and counts matching traffic on them as an error.

### Routing and ownership

- **Filter.** The [XDP program](src/xdp/feed.bpf.c) passes unrelated frames to Linux. The [frame parser](include/feed/frame.h) accepts Ethernet with up to two VLAN tags and unfragmented IPv4 UDP addressed to the configured IP and port. It checks header lengths and excludes Ethernet padding. The receiver checks the frame again, caps the payload at 1,472 bytes and [validates the IPv4 and UDP checksums](src/xdp/checksum.hpp). A zero UDP checksum is permitted on IPv4. Only then does the existing Mold and ITCH handler see the payload.
- **Attachment.** A private XSKMAP refers to one receive socket. A BPF link owns the attachment. The loader refuses to replace another program. Both paths detach as soon as the receiver finishes draining, before reading final counters or selecting percentiles. Closing the link also cleans up on exceptions. A separate membership socket joins multicast on the requested device. It receives no feed on the AF_XDP path.
- **Modes.** The default is `--xdp-mode native --bind copy`. `--xdp-mode generic` exercises the software fallback explicitly. `--bind zero-copy` requires native XDP and a supporting driver. The loader forces the requested [AF_XDP bind mode](https://docs.kernel.org/networking/af_xdp.html) and checks `XDP_OPTIONS_ZEROCOPY` before readiness. A mismatch or unsupported mode fails the run.
- **Rings.** One thread owns the [RX and FILL rings](src/xdp/socket.hpp). For an RX capacity of N, copy mode uses N aligned 4 KiB frames plus a spare batch of 64 for returns. Zero-copy keeps 2N frames to accommodate descriptors posted to the NIC. The FILL ring has 4N slots in both modes. Filling it completely in an early test left no space for returned frames while the kernel's published consumer index lagged behind RX. The extra slots resolve that without a retry loop. After synchronous decoding the receiver returns each frame's aligned base exactly once. It uses libxdp's acquire/release helpers and calls `poll` for explicit wakeups or blocking waits. In zero-copy mode it also checks the wakeup flag after every refill so an RX backlog cannot delay restarting a starved driver. This path still needs a physical NIC test.
- **Loss.** In addition to common session checks, the receiver reports AF_XDP drop, invalid descriptor, ring-full and fill-starvation counters. It reconciles BPF matches with consumed packets, including controls. Bad checksums, redirect failures, unmatched totals or any counter indicating loss invalidate the run. Counters can overlap and must not be added together.

### Paired measurements

The comparison runs the same C program at native XDP ingress on both paths. In timing mode it reads `bpf_ktime_get_ns()` before parsing. For data packets the program stores the timestamp and full first-message sequence in a memory-mapped array indexed by the low 18 sequence bits. The socket branch returns `XDP_PASS` and reuses the [UDP receive loop](src/udp/receive.hpp). The AF_XDP branch redirects to the selected socket. Each branch consumes the timestamp once per packet and samples `CLOCK_MONOTONIC` after materializing each decoded message. An occupied slot, missing timestamp or sequence mismatch invalidates the measurement. The 4 MiB table is pre-touched before attachment.

The single RX queue publishes the slot before packet delivery. RX ring release/acquire or the socket queue lock orders those BPF stores before the reader. The reader releases the slot by clearing the timestamp after reading both fields. The live test deliberately leaves a slot occupied with a truncated datagram, then sends a complete session. Both paths must report the collision and suppress percentiles even when the message count matches.

This interval includes validation, queuing after XDP and the cost of the measurement itself. It excludes everything before the XDP hook, including time waiting for the driver to run. The standalone UDP software timestamps above have a different starting point. Physical NIC arrival measurements remain outstanding.

The veth sender initially handed the peer partial checksums. All 20,219 frames in a one-million-message test failed the wire checksum check. The paired harness now completes checksums in software on the sending interface on both paths. This disables UDP segmentation on the virtual link, so the harness rejects `--gso` in these runs.

Run from the repository root using the pinned uncompressed day described under [full-day CPU work](#full-day-cpu-work). In paired mode each configuration runs one unscored warm-up per workload, then the measured configurations run in forward and reverse order. Reverse the starting path between sweeps.

The paired latency benchmark requires at least 99% of data sends to return within 100 µs of schedule. This is a development criterion on send-call completion. Set `MAX_LATE_PPM` before a run to choose a different allowance in parts per million. The default is 10,000. A miss prints `pacing_valid 0`, retains the raw observations and fails the sweep even if delivery was complete. Keep failed runs for diagnosis and exclude the affected comparison from performance claims. The standalone verification command checks delivery without imposing a pacing budget.

Optional `NAPI_CPU=1` pins the private veth's native XDP receive processing to CPU 1 for both latency paths. This needs threaded NAPI and `pgrep` from procps. The harness checks the per-CPU XDP match counters after detach. Keep the same setting on both paths and report it. The uninstrumented UDP throughput baseline has no XDP attachment and uses the default veth scheduling.

```sh
CONFIGS="udp:8 xdp:8" ./bench/udp.sh --compare build/day.itch > build/compare-1.txt
CONFIGS="xdp:8 udp:8" ./bench/udp.sh --compare build/day.itch > build/compare-2.txt
WORKLOADS=full ./bench/udp.sh --compare build/day.itch > build/compare-full.txt
NAPI_CPU=1 WORKLOADS="close paced" ./bench/udp.sh --compare build/day.itch > build/compare-threaded.txt
```

### Initial AF_XDP development results

These runs predate the packed sender plan, warm-ups and pacing checks described above. UDP ran first in each mirrored sweep. The cold start and sender lateness prevent ranking the receivers from these figures.

Lima VM on Apple M5 Pro, 4 ARM64 vCPUs, 12 GiB, Ubuntu 24.04.5, Linux 6.8.0-147-generic. GCC 13.3 Release, Clang 18 BPF target, libxdp 1.4.2 and libbpf 1.3.0. Multicast over veth, MTU 1,500, software checksums, sender batch 32 on CPU 2 and receiver on CPU 3. Both receivers spun with a batch cap of eight. The latency runs used native XDP pass or redirect on queue 0. AF_XDP used copy mode. No physical NIC was involved.

The following **p50 / p99 / p99.9 in ns** are medians of four per-run percentiles per path at `--speed 1`. All 24 burst trials passed delivery and timestamp checks.

| Exchange window | UDP with XDP pass | AF_XDP |
| --- | ---: | ---: |
| 11:00:00 for 2 s | 666.5 / 1,104 / 12,167 | 666.5 / 2,708.5 / 9,771.5 |
| 09:30:00 for 1 s | 708 / 2,104.5 / 16,271 | 625 / 2,438 / 18,271 |
| 16:00:00 for 1 s | 645.5 / 917 / 11,104 | 500 / 938 / 9,937.5 |

The 21 ns difference at the close is smaller than one tick of the VM counter measured in the follow-up. The medians hide scheduling variability. One AF_XDP opening run reached 1,634,390 ns at p99.9. At the close a median 189,826.5 UDP and 128,677 AF_XDP sends out of 1,010,803 returned more than 100 µs late. The offered schedules were identical, but the actual pacing differed enough to rule out attributing the gap to kernel bypass alone.

- **Capacity.** A closing trial with 4,096 RX slots hit 3,550 ring-full events and failed. Both 8,192 and 16,384 passed the subsequent burst sweep. The initial `--ring-size 16384` used 128 MiB of packet memory. The later pool adjustment preserves this RX capacity. A larger ring can also hide backlog, so inspect tail latency alongside losses.
- **Page faults.** Explicitly touching writable timestamp pages and both ring mappings before attachment reduced the receiver's minor faults from 1,091 to four on the closing slice. No timed run reads a reference file.
- **CPU cost.** A separate `perf record -e cpu-clock -F 997` closing throughput profile saw 58,887,116 empty polls and 87.55% of samples in the vDSO. Checking idle deadlines every 64 spins in a separate four-run experiment left p50 unchanged and worsened median p99.9 from 7,583 to 8,520.5 ns. We retained the simpler timeout check.

For **full-day throughput**, the sender packed packets with `--max` and both receivers disabled per-message timing. UDP ran with XDP detached. AF_XDP used native redirect and copy mode. We repeated the full sweep with `WORKLOADS=full CONFIGS="udp:1 xdp:1" RX_WAIT=block` to include the fastest socket configuration from the previous stage. Each cell is the median completed rate of two drop-free days, in millions of messages per second.

| Receive configuration | UDP | AF_XDP |
| --- | ---: | ---: |
| Polling, batch 8 | 43.91 | 49.03 |
| Blocking, batch 1 | 56.12 | 50.44 |

The ranking changed with the wait strategy. Comparing only polling would have missed the fastest configuration. The VM shares CPU and network resources with the sender and `--max` produced different offered rates. These observations establish neither a receiver ceiling nor the effect of NIC zero-copy.

As a separate fixed-rate check, both paths verified the entire reference at a requested 20 million messages/s and matched all 8,251,407,909 bytes. We also ran the following instrumented replays at that rate. Allocate 8 bytes per expected message for latency samples, 2,149,958,240 bytes for this day. The ordinary UDP receiver uses `RX_PATH=pass` here so both paths share the XDP ingress clock.

```sh
for path in pass xdp xdp pass; do
    sudo env TX_CPU=2 RX_CPU=3 RX_PATH="$path" RX_MODE=latency TX_CHECKSUM=software \
        RX_EXPECT=268744780 ./scripts/replay-netns.sh build/day.itch --rate 20000000 || exit 1
done > build/compare-paced.txt
```

Each trace had 268,744,780 valid samples with no reported loss. The sender averaged between 19,999,997 and 19,999,999 messages/s in all four runs. The UDP tail moved substantially on the repeat, so the table preserves the individual runs in execution order.

| Full day, polling 8 | p50 ns | p99 ns | p99.9 ns | Sends over 100 µs late |
| --- | ---: | ---: | ---: | ---: |
| UDP | 1,417 | 29,706 | 353,806 | 35,511 |
| AF_XDP | 1,000 | 13,332 | 58,163 | 10,703 |
| AF_XDP | 1,000 | 14,083 | 59,122 | 26,721 |
| UDP | 1,458 | 13,208 | 27,665 | 1,750 |

### Sender and measurement follow-up

The same 4-vCPU M5 Pro VM rebooted into **Linux 6.8.0-155-generic**. These development runs use Ubuntu 24.04.5, 12 GiB, GCC 13.3 Release, libxdp 1.4.2, libbpf 1.3.0, multicast veth, MTU 1,500 and software checksums. The sender runs on CPU 2 with batch 32 and the handler on CPU 3. AF_XDP uses native redirect, queue 0, copy mode and 16,384 RX slots. The experiments through the isolated full-day check used the original 128 MiB pool unless stated otherwise. UDP uses native pass for paired latency and no XDP for throughput. The ARM counter frequency register read 24 MHz. The smallest positive delta in one million consecutive monotonic reads was 41 ns.

A separate full-day `--max` profile with `perf record -e cpu-clock -F 997` found 180,882,924 empty AF_XDP polls. Two vDSO instructions accounted for 48.83% of receiver samples. In the sender, 11.87% of process samples were in `transmit`, concentrated in the loop that followed the next record length. We moved packed boundary calculation into validation on both paths. The sender prints `input_prepare_ns` and `packet_plan_bytes` separately to make this cost visible.

The following are **median completed millions of messages/s** with timing off. We alternated the original Stage 4 build and the packed plan in A B B A order, reversing the path order between pairs. Each polling cell covers four full days and each blocking cell two. All 24 runs passed loss checks. The original sender source is at `c997945`. For a sender-only rerun, build that revision's `itch-replay` and substitute it beside the current receivers in a separate build directory. Run `WORKLOADS=full ./bench/udp.sh --compare build/day.itch` on each build, setting `BUILD_DIR` accordingly. For the second configuration also set `RX_WAIT=block CONFIGS="udp:1 xdp:1"`.

| Path and wait strategy | Original | Packed plan |
| --- | ---: | ---: |
| UDP polling, 8 | 44.49 | 40.73 |
| AF_XDP polling, 8 | 52.94 | 59.60 |
| UDP blocking, 1 | 53.81 | 60.44 |
| AF_XDP blocking, 1 | 49.65 | 51.08 |

The best observed configuration on each path improved in this experiment. **Polling UDP regressed** in all four runs relative to the original range. The shared veth link couples send and receive work. These rates describe the entire replay and establish no receiver ceiling.

At a requested 20 million messages/s both optimized paths independently reconstructed all 8,251,407,909 bytes and matched every type count. Separate full-day latency trials used the same A B B A order, polling eight. The cells show the median p50 / p99 / p99.9 in ns from two runs. All eight trials decoded every message. The sender averaged 19,999,996 to 19,999,999 messages/s, rounded to integers. One original AF_XDP trial missed the subsequent pacing criterion, so the table is diagnostic only. UDP p99 increased with the plan.

| Common XDP ingress to decoded message | Original | Packed plan |
| --- | ---: | ---: |
| UDP | 1,583.5 / 21,146 / 103,061 | 1,562 / 37,270.5 / 102,645.5 |
| AF_XDP | 1,146 / 27,603.5 / 128,415.5 | 1,062.5 / 14,437.5 / 22,791 |

Additional experiments used polling with batch eight.

- **Packet memory.** In a separate A B B A test repeated twice with the original sender, 2 KiB AF_XDP frames halved the pool to 64 MiB. Median full-day throughput fell from 56.03 to 52.74 million messages/s. Closing p50 / p99 / p99.9 moved from 458 / 771 / 10,730 to 417 / 688 / 9,313.5 ns. Both closing schedules missed the pacing criterion. We kept 4 KiB frames.
- **CPU placement.** The default veth ran almost all XDP matches on the sender CPU. With threaded NAPI on CPU 1, the median number of closing sends over 100 µs late fell from 259,264.5 to 14,521.5 for UDP and from 148,413.5 to 6,718.5 for AF_XDP across four trials per setting. The additional handoff raised median p99.9 from 17,646 to 28,978 ns and 11,145.5 to 34,853 ns respectively. In two subsequent mirrored sweeps with warm-ups, all 12 runs executed every match on CPU 1. Two of eight scored runs failed pacing despite complete delivery.
- **Offline reporting.** On the same 268,744,780 AF_XDP intervals from a 20 million messages/s replay, selecting each rank over the whole array took 701.6 and 830.2 ms. Reusing partitions took 465.9 and 512.0 ms in A B B A order with identical results. The timer excluded resetting the sample array between trials. This affects only the report after reception.

#### Full-day check with isolated receive processing

`NAPI_CPU=1 CONFIGS="xdp:8 udp:8" WORKLOADS=paced ./bench/udp.sh --compare build/day.itch` replays at 20 million messages/s with the follow-up configuration above. Both paths warmed up once. Every measured run executed all 5,746,655 XDP matches including controls on CPU 1, decoded 268,744,780 messages and passed both delivery and pacing checks. Input validation and planning took 808–851 ms rounded to the nearest ms across the four measured runs.

| Run order | Achieved messages/s | Sends over 100 µs late | p50 ns | p99 ns | p99.9 ns |
| --- | ---: | ---: | ---: | ---: | ---: |
| AF_XDP | 19,999,998 | 1,306 | 4,500 | 30,167 | 93,959 |
| UDP pass | 19,999,998 | 631 | 6,625 | 22,583 | 42,793 |
| UDP pass | 19,999,996 | 1,950 | 5,584 | 16,459 | 32,709 |
| AF_XDP | 19,999,999 | 205 | 4,541 | 27,417 | 83,418 |

The median and tails favored different paths. Two runs each cannot establish a stable ranking. Send completion is only an upper bound on kernel acceptance, and this test does not match the packet-by-packet arrival schedule. The interval starts at XDP and includes clock reads for earlier messages sharing a datagram. Timed runs can also encounter timestamp slot reuse before exhausting RX space because the index advances by message count. A collision invalidates the timing even if the feed is complete.

#### Copy-mode frame count

With 4 KiB frames and the packed sender, a second A B B A experiment repeated twice reduced the frame count from 32,768 to 16,448. The 16,384-entry RX ring stayed the same. The receiver now reports `umem_bytes`. The default copy pool takes **64.25 MiB**. All eight full-day runs and eight closing bursts completed without loss or FILL starvation.

| Pool | Median full-day `--max`, million messages/s | Closing p50 / p99 / p99.9 in ns |
| --- | ---: | ---: |
| 128 MiB | 60.70 | 458.5 / 791.5 / 7,708.5 |
| 64.25 MiB | 60.47 | 437.5 / 792 / 7,834 |

These tests used polling eight with default veth scheduling. The closing runs missed the pacing criterion. The smaller pool saves 63.75 MiB with a small observed throughput decrease and no clear latency advantage. The zero-copy pool remains unchanged until tested with a physical NIC.

With the smaller pool, a separate full-day AF_XDP verification at a requested 20 million messages/s matched every byte. One final instrumented replay with NAPI on CPU 1 recorded 268,744,780 valid intervals at 19,999,994 messages/s with 1,183 sends over 100 µs late. Its p50 / p99 / p99.9 were 4,457 / 20,497 / 39,161 ns. This was an unpaired regression check. The variation from the earlier tails is another reason to repeat on the target NIC.

## Benchmark protocol

Run `./scripts/verify-day.sh --benchmark build/trials --napi-cpu 1` from the repository root. Use a fresh results directory. This builds, tests and verifies both paths before running the [paired sweep](bench/compare.py). The measurement process uses an uncompressed input. Decompression, hashing, packet planning, reference decoding and report generation are outside the clocks.

For repeated experiments on an already verified file, the following runs only the sweep. The command checks the SHA-256 of the entire uncompressed day before taking any slice. Use `--host` to identify hardware hidden by a VM.

```sh
./bench/compare.py build/day.itch build/trials --napi-cpu 1 --host "Apple M5 Pro, Lima, 12 GiB"
```

- **Order.** Each workload gets one unscored warm-up per path followed by UDP, AF_XDP, AF_XDP, UDP. The starting path alternates between workloads. Increase `--rounds` in pairs. The temporary veth driver uses a fresh namespace pair per trial with the same software checksum policy and one sender and receiver pinned to different CPUs. Both paths use the same packet plan and polling parameters. A warm-up must deliver the whole stream cleanly.
- **Latency.** The [shared timestamp](#paired-measurements) starts at XDP ingress and ends when an individual decoded message is materialized. An entire datagram shares one arrival time. This includes waiting for earlier messages in the packet and excludes time before XDP runs. The regular, opening and closing slices use exchange offsets at original speed. The packed day uses `--latency-rate 10000000`. A slower replay can change queueing even with the same input. All four workloads have their own results.
- **Distribution.** The receiver writes one 64-bit interval per message into preallocated memory. Once drained and detached, it selects exact nearest ranks, then counts the same samples into 976 fixed bins. `latency_bin_ns lo hi count` has inclusive bounds. Empty bins are omitted. Width starts at 1 ns and doubles at 32 ns and each subsequent power of two. The scorer checks the counts, bounds and the bin containing each rank. It reports medians of per-trial percentiles only when both arms pass every trial. It never pools samples across runs.
- **Rate.** Disable per-message clocks. UDP runs with XDP detached. AF_XDP uses native redirect and the selected bind mode, which defaults to copy. Test all specified rates, including rates above a failure, to reveal nonmonotonic results. For each path, the summary pairs the highest target passing every repetition with the slowest measured completion rate at that target. A lower point with loss, backlog or invalid receiver evidence blocks a higher claim. A lower point that failed only on pacing is inconclusive. This gives a repeatable point on a finite grid. The receiver ceiling can remain unknown, especially when the sender falls behind.
- **Eligibility.** Require successful exits, matching sender and receiver packet and control totals, the expected message count, zero loss or transport errors, valid timestamps in timed runs and zero major faults in the measured regions. At most 1% of data packets may return from the send call more than 100 µs late. This tests userspace dispatch and cannot establish precise wire pacing. All packets in a batched call use its return time. The send duration must stay within 0.1% of the schedule. Also reject a worst send delay exceeding the larger of 1 ms and 0.1% of the scheduled duration. This catches a stall followed by a catch-up burst even if the average rate recovers. For throughput the same budget also covers any backlog. Completed rate is the message count divided by the time from sender start until the later of last send return and the receiver batch containing the final decode. This calculation requires the same host monotonic clock.
- **Evidence.** `manifest.json` and `cpu.txt` describe the machine, settings and binary hashes. Each log contains both endpoints' raw counters. `trials.jsonl` records the commands, exit status, actual rates and failure reasons. Trial zero is the warm-up. `summary.json` contains only eligible comparisons, with null for a withheld comparison. A failed trial produces a nonzero sweep exit even when other points pass. Endpoint diffs go to stderr so repeated context lines cannot corrupt the counter stream. Rechecking the executable and harness hashes at the end detects changes before publishing a summary. Inspect sender lateness before interpreting a failed rate as receiver loss.

**Tail eligibility.** A 1% late-packet allowance can swamp a 0.1% tail. The final scorer also withholds p99 if any scored trial exceeds 1,000 late packets per million, and p99.9 above 100 per million. These screening thresholds leave a factor of ten relative to each tail. They use packet counts, while latency uses message counts. Packet sizes vary and a burst can affect subsequent packets, so passing does not guarantee an undistorted tail. Raw histograms and per-run ranks remain available for diagnosis.

Use `--limit 20000000` for a short fixed-rate prefix. This leaves the exchange slices intact. Use an empty `--rates` or `--latency` list to skip that part. Set `--batch` and `--wait` for both receivers and vary `--rcvbuf` and `--ring-size` separately. Repeat the same grid for both paths when tuning. The [earlier blocking results](#sender-and-measurement-follow-up) are a reason to include batch one and blocking waits alongside polling before making a capacity claim.

### Physical link protocol

[Run from the receiving host](bench/LINK.md). Reuse a dedicated private link for the whole paired schedule. SSH starts the sender on the second machine over the management network. A second port in a separate network namespace also works on a single host. The [link inspector](bench/inspect_link.py) checks the route, device ownership, queue and existing XDP state before any replay. It records driver settings and rejects virtual hardware unless explicitly in development mode. A short live pass and redirect test checks the selected native mode. A clean probe alone cannot earn a score.

**Flow and packet size.** Unicast allows private networks without multicast forwarding. MoldUDP64 framing and the ITCH bytes are unchanged. Both sides bind to the selected interface and address. The sender rejects local destinations and fixes its source port so the receive hash stays stable. A new ten-character session identifies each run. With MTU at least 1,500 at both ends, the UDP payload cap is 1,472 bytes. With a smaller supported MTU it is 1,422 bytes. Subtract 20 more bytes for MoldUDP64. An independent walk of the length prefixes, starting a new datagram whenever the next complete record would exceed the remainder, gives 5,746,639 and 5,954,214 packed data packets respectively. The scorer requires that count and both receivers must independently reconstruct the full day before timing. Exchange-time slices start at pinned byte offsets on the sender. Slicing and file validation precede dispatch.

**Time boundaries.** Packet latency still uses the common receiver-side XDP clock. It excludes wire propagation, interrupt moderation and waiting before XDP executes. There is no cross-machine clock subtraction. For throughput each receiver reuses its timeout clock read after a batch. If the first data batch has decoded `k` messages at `t1`, and the batch reaching the last message `N` finishes at `t2`, the active rate is `(N - k) / (t2 - t1)`. The last sample stays frozen during end-marker drain. A single batch gives no interval. The sender reports its own dispatch rate. The summary gives separate minima for the two rates. A fast catch-up interval or a slow drain outside the 0.1% budget disqualifies a paced throughput point. This cannot measure backlog already present before the first receiver sample or a constant queueing delay. The shared-clock calculation above remains specific to the temporary veth driver.

**Bursts.** A common XDP hook does not guarantee equal delay before the hook. When the driver polls a batch, processing earlier packets can delay the next invocation. The AF_XDP consumer may also wait for a redirect flush after the invocation. Keep those distributions diagnostic. Do not rank wire-to-decode burst latency without comparable hardware receive timestamps and a measured conversion to the receiver clock. Private unicast results apply to that delivery path. Multicast socket fan-out can change the comparison.

**Link checks.** Attaching XDP can disrupt carrier. After the receiver signals readiness, both endpoints must observe stable carrier and resolve their neighbours before the sender starts. For a known physical link speed, reject full-day fixed rates whose minimum serialized size exceeds the slower port. The calculation adds 86 bytes per packed datagram to the source byte count, covering Mold, IPv4, UDP, Ethernet framing, preamble and inter-frame gap. This lower bound excludes control traffic, provider overhead and shaping. It makes the 40M and 60M points ineligible on 10 GbE. Prefix and exchange-time workloads require separate pacing checks.

**Evidence.** Record both endpoints' settings, sender binary and day hashes, queue, bind mode, CPU choices, source and destination, offload configuration and before/after driver counters. Recheck the input and configuration at the end of the sweep. Record PCI IDs, interrupt affinity, receive packet steering, CPU governor and pause settings where available. Withhold a physical latency pair if XDP ran on multiple CPUs or changed CPUs between measured trials. UDP throughput runs with XDP detached, so inspect IRQ placement and pause counters separately before making a capacity claim. Driver packet counters can account for redirects differently, so delivery is reconciled with the observed feed and XDP counters. A link or sender bottleneck can hide the receiver's limit. A copy-mode result cannot establish zero-copy performance.

### Dallas hardware checks

The two Dallas 10 hosts each have two Intel Xeon Platinum 8260 CPUs, 384 GB RAM and Intel X710-T4 10 GbE ports. Both run Ubuntu 24.04.5 with Linux 6.8.0-163-generic, the in-tree `i40e` driver, firmware 9.50, GCC 13.3 Release, Clang 18, libxdp 1.4.2 and libbpf 1.3.0. The test link uses private unicast with MTU 1,500. Management uses a separate interface. The reported hardware RX timestamp filters cover PTP traffic only. We therefore start at native XDP entry on both paths and make no wire-to-decode claim.

**Keep the receiver fixed.** Both hosts use CPU 6 for the application and CPU 8 for the single data queue's interrupt, on the NIC's NUMA node. The queue has 2,048 RX and TX descriptors. Both ports report pause disabled. We used polling with batches up to eight, 32 MiB reported socket buffer for UDP and a 16,384-entry RX ring for native zero-copy AF_XDP. In an [alternative probe](results/dal10/blocking.tar.gz) with one packet per blocking call, UDP passed but the AF_XDP receiver timed out with zero XDP matches. That disqualifies the pair. We have no evidence that polling is optimal across all configurations.

**Timer reset on XDP attach.** On the sender's matching X710, attaching native XDP for either pass or zero-copy redirect changed both timers from fixed 2 µs RX and 20 µs TX to adaptive 50 µs. Detaching reset them again. These [no-traffic attachment checks](results/dal10/timers.txt) deliberately expire without a feed. A before/after check alone could miss different settings during replay. With `rx.restore_coalescing` enabled the coordinator restores and reads back the entire original coalescing report after the receiver signals readiness, before releasing the sender. A mismatch prevents dispatch. It repeats the check after teardown. All of this runs outside the timed interval.

**Shared handler CPU cost.** On sender CPU 6 with the performance governor, three measured passes over all 268,744,780 messages in prebuilt datagrams averaged 13.16 thread CPU ns/message. This exercises the shared handler, sequence tracking and throughput sink in memory. It excludes packet construction, I/O and the NIC. To isolate the per-message clock and store, we also alternated the throughput and timing sinks in ABBA order three times per exchange-timed slice. Each observation includes six passes after one warm-up. Median paired overhead was 17.90 ns/message at the open and 17.16 ns/message at the close, with zero major faults. This calibration omits the XDP timestamp lookup. We keep timing disabled for throughput and never subtract these costs from latency. See the [raw observations](results/dal10/cpu.log) and rerun with `CPU=6 bash results/dal10/cpu.sh` after preparing the day.

#### Why the full day mattered

The [refined sweep](results/dal10/refined.json) showed millisecond p99.9 on both paths even though p99 stayed below 5 µs. A separate perf run at the same rate on the first 50M messages showed p99.9 of 9,915 ns for UDP and 5,310 ns for AF_XDP. Shortening the trace had hidden the problem.

We repeated perf over the whole day, sampling CPU clock every 1,003,009 ns and recording scheduler switches. The millisecond tails returned. In the first-to-last decode window neither receiver was scheduled out for more than 72 µs at a time. The CPU samples showed periodic page-table work. Each path had 46 samples in `change_pte_range` and 29 in `vm_normal_page`, clustered roughly every 2.7 seconds. Storing one 64-bit latency per message creates a 2,149,958,240-byte array. We suspected automatic NUMA balancing was scanning this working set, even though the receiver stayed on one CPU.

We disabled automatic NUMA balancing on the **receiver only** and repeated the 5M messages/s latency workload and the 16M/s throughput point. The [follow-up](results/dal10/fixed.json) kept the same binaries, NIC settings, CPU placement, schedule and scoring. Unscored reference verification ran at 10M/s instead of 5M/s. The table gives nanoseconds from native XDP entry to decoded message, taking the median of two full-day nearest ranks per path in mirrored order after warm-up.

| RX NUMA balancing | Path | p50 ns | p99 ns | p99.9 ns |
| --- | --- | ---: | ---: | ---: |
| On | UDP | 2,523.5 | 4,183 | 4,420,557.5 |
| On | AF_XDP | 1,511.5 | 2,403 | 3,802,050.5 |
| Off | UDP | 2,600.5 | 4,095.5 | 9,825 |
| Off | AF_XDP | 1,509 | 2,329.5 | 3,650 |

Most of the change at p99.9 was common to both receivers. UDP p50 actually rose by 77 ns. Within the final configuration, UDP p99.9 was 9,866 and 9,784 ns, versus 3,648 and 3,652 ns for AF_XDP. Two repetitions demonstrate repeatability on these hosts over a short interval. They do not characterize day-to-day variation. Automatic balancing is a system-wide policy that can benefit workloads with changing CPU or memory placement. The benchmark never changes it implicitly.

**Reversal check.** We repeated both full-day traces with balancing off, then restored it and traced both paths again. The following are individual **unscored** p99.9 readings at 5M messages/s. Sample counts combine `change_pte_range` and `vm_normal_page` on the receiver thread within each decode window. See [the trace script](results/dal10/trace.sh) and [sample timestamps and switch intervals](results/dal10/profile.tar.gz).

| RX NUMA balancing | UDP p99.9 ns | UDP samples in those functions | AF_XDP p99.9 ns | AF_XDP samples in those functions |
| --- | ---: | ---: | ---: | ---: |
| On | 4,233,671 | 75 | 4,310,165 | 75 |
| Off | 9,828 | 0 | 3,558 | 0 |
| Restored | 3,716,214 | 83 | 3,626,065 | 75 |

The repeated disappearance and return of both the kernel work and the long tail implicate automatic balancing on this machine. Sampling does not identify the precise memory range scanned or prove that every outlier has the same cause. A receiver without the timing array can have a different memory footprint. We keep these traces separate from the scored table.

#### Delivery and sender limits

The [first sweep](results/dal10/paired.json) passed the 10M messages/s throughput target on both paths. We rejected latency at that same load because one sender stall lasted 27.624 ms. Sender lateness also invalidated every exchange-time comparison, including the opening and closing bursts. We retained all rejected trials and repeated the full-day latency comparison at 5M/s. Neither pacing thresholds nor the trading day changed.

In the [second sweep](results/dal10/refined.json), both paths passed 12M, 14M and **16M messages/s** with per-message timing off. All four scored 16M runs had zero sequence gaps or duplicates. Out of 5,746,639 data packets per run, 39,747 to 49,226 returned from the send call over 100 µs late. At 18M that range rose to 90,850–105,956. Every repetition exceeded the 1% limit. The 20M, 21M and 23M trials in the first sweep also failed sender pacing. The highest passing target establishes a lower bound on receiver capacity. It gives no evidence of a throughput advantage for either receiver.

For both sweeps, queue interrupt deltas stayed on CPU 8. Sender counters showed no increase in pause, drop or error counts checked. Some RX packet counters reset across XDP changes. We therefore use end-to-end sequence numbers, transport counters, XDP matches when attached and exact totals for delivery. The separate verification runs compared every decoded message against the independent reader and reconstructed the entire input byte for byte.

**Where the sender falls behind.** An [offline walk of the actual packet plan](results/dal10/schedule.txt) computes the next available transmit time on an otherwise idle 10 GbE port. It finds no serialization backlog at the 18M target. The close has 1,671 datagram deadlines in its busiest sliding millisecond, versus 582 for the packed day at 16M/s. This calculation separates scheduled demand from measured dispatch. It cannot identify a specific sender bottleneck or account for provider shaping. A faster replay engine should demonstrate headroom on these same schedules, including the bursts, before another receiver comparison.

#### Where time goes on the receiver

The [separate perf recording](results/dal10/profile.tar.gz) covers the first 50M messages at 10M/s in throughput mode. We sampled CPU clock at 997 Hz, filtering to the receiver task on CPU 6 between the first and last decode batches. The kernel accounted for 3,652 of 4,985 UDP samples. Hot symbols included `do_syscall_64` (772), `do_recvmmsg` (202), `__skb_recv_udp` (196), `aa_inet_msg_perm` (191) and `_copy_from_user` (189). Polling includes substantial work on empty receives.

For AF_XDP, 1,499 of 4,984 samples were in the kernel, including `do_syscall_64` (414), `do_sys_poll` (325), `xsk_poll` (199) and `i40e_xsk_wakeup` (129). The receiver counted 7,063,084 wakeup requests. The vDSO accounted for 1,666 samples even with per-message timing off. These counts describe CPU use, including idle deadline checks. They cannot attribute a fraction of packet latency to each symbol. The archive reports CPU 8 separately, including idle and unrelated tasks.

### Development measurements

The following sweep, regression checks and profiles used an Apple M5 Pro with a 4-vCPU, 12 GiB ARM64 Lima guest, Ubuntu 24.04.5, Linux 6.8.0-155-generic, GCC 13.3 Release, libxdp 1.4.2 and libbpf 1.3.0. The link was multicast veth, MTU 1,500, software checksums and no segmentation. TX used CPU 2 and batches up to 32. RX polled on CPU 3 in batches up to eight. The socket reported 32 MiB. AF_XDP used queue 0 with 16,384 RX slots, native XDP and copy mode. For latency only, both paths used native XDP with threaded NAPI on CPU 1. These are VM diagnostics.

The first sweep used two scored trials per path after warm-up. We tightened the worst-stall and tail checks after review and applied them to all 60 saved trials. The revised checks preserved the rate decisions, excluded the opening pair and withheld all p99 and p99.9 comparisons. The table shows **individual diagnostic readings** in ns from the two complete fixed-rate days per path, in execution order. The target was 10M messages/s. Each row has 268,744,780 measured intervals.

| Path | p50 | Raw p99 | Raw p99.9 | Packets over 100 µs late / 5,746,639 |
| --- | ---: | ---: | ---: | ---: |
| AF_XDP | 2,875 | 19,083 | 91,666 | 2,340 |
| UDP | 3,708 | 21,750 | 261,290 | 15,795 |
| UDP | 3,584 | 21,041 | 116,291 | 4,939 |
| AF_XDP | 2,875 | 9,750 | 54,500 | 1,315 |

The regular slice had 2 late packets on one UDP trial and 530 on the corresponding AF_XDP trial out of 60,889. An opening trial had a 1,868,014 ns sender stall. Three of four closing trials exceeded the 1% lateness limit. On veth, waiting in the peer ring before XDP is invisible, while batching after XDP is included. Work done by the two paths can change when the next packet reaches the hook. These observations do not establish a physical arrival-to-decode ranking.

For throughput, the polling sweep delivered every message without a gap at every requested rate. The sender missed the schedule before either receiver showed loss. At the highest eligible targets, the slowest completed runs were **19,999,997.02 messages/s at 20M requested** for UDP and **29,999,987.04 at 30M requested** for AF_XDP. Every scored trial drained within 458 ns of the last send return or had already finished. The sender CPU can also execute peer receive work on veth, so the two schedules stressed it differently. These are end-to-end observations with unresolved receiver ceilings.

We repeated the four higher targets with blocking receives and one packet per call, the earlier high-throughput UDP configuration. Both paths again delivered every message. Neither met the pacing budget at 30M, 40M, 50M or 60M messages/s. The longest final drain was 26,626 ns. The blocking run used the final eligibility rules from the start.

```sh
./scripts/verify-day.sh --benchmark build/block --wait block --batch 1 --napi-cpu 1 \
    --latency open close --rates 30000000 40000000 50000000 60000000
```

A separate negative control requested a 4 KiB UDP receive buffer and replayed a 20M-message prefix at targets of 40M and 60M messages/s. All six UDP trials including warm-ups reported real drops. In one trial, 1,068 dropped datagrams accounted for 48,704 missing messages. The sweep still completed all twelve trials across the two paths and retained the failed reports.

For the A B B A check against `e180b14`, we reversed transport order each pass and sent the first 50M messages with `--max`. Median completed throughput moved from 40.89 to 39.76 million messages/s on UDP and from 58.49 to 58.97 on AF_XDP. All eight runs completed without loss. Seven of 16 opening and closing latency trials exceeded the original 1% late-packet budget. One new UDP opening run recorded p99 of 2,414,300 ns and p99.9 of 8,083,389 ns despite meeting that budget. These results leave the UDP slowdown unresolved. The histogram adds an offline read of the interval array without modifying the per-message callback.

### Private link rehearsal

The same Lima VM, compiler, CPU assignments, software checksums and native copy mode described above ran both ends of a preconfigured unicast veth pair. There was no NAPI pinning on the private link. With MTU 1,450 and 1,422-byte UDP payloads the independent verification run requested 5M messages/s. Both paths matched all 268,744,780 records and 8,251,407,909 bytes in 5,954,214 data packets per path with zero gaps, duplicates or checksum errors. The scorer withheld all paired latency results for the opening and closing slices and the 20M-message prefix at a requested 10M/s. Dispatch stalls exceeded the budget. Both paths delivered the prefix at a requested 60M/s but the sender overran the schedule in all scored trials.

A second rehearsal used the same unicast setup with MTU 1,500. At a requested 10M messages/s both verification runs matched every record and source byte in 5,746,639 data packets. All four scored full-day trials at a requested 20M messages/s delivered every message but missed the 1% pacing criterion. Between 60,887 and 131,022 data packets per trial were over 100 µs late. Only the median was eligible for the regular exchange-time slice. No physical rate or tail latency follows from these runs.

One failed sender trial on the smaller MTU had an elapsed time of 724,221,117 ns and an RX active interval of 724,224,741 ns. Treating that 3,624 ns difference as proof of receiver backlog was too strict. On an overrun the sender already fails. Only flag a long receiver interval as an additional failure if it exceeds actual dispatch duration by more than the 0.1% budget. Applying the change to all 34 saved runs removed this one warning and left every eligibility decision unchanged.

To check the added batch accounting, we also alternated the prior build (`cd26d55`) and the new build in A B B A order on the earlier multicast setup. Both reused the existing per-batch clock read. Across two unpaced 50M-message runs per build, UDP completion ranged from 26.28–33.09M messages/s before and 28.16–28.32M after. AF_XDP ranged from 28.66–40.51M before and 29.13–38.58M after. All 16 opening and closing latency trials breached the sender budget. These ranges show run-to-run variation. They do not establish an improvement or rule out a regression.

After the dispatcher and startup changes, we repeated full-day verification on the MTU 1,450 private link with 3 GiB of guest RAM. Both paths again matched all 268,744,780 messages, 8,251,407,909 bytes and 5,954,214 data packets with zero sequence or transport errors. At a requested 5M/s the sender incurred major faults and returned over 100 µs late for 921,947 packets on UDP and 1,108,616 on AF_XDP. This run verifies correctness only.

### Handler CPU cost

GCC 13.3 kept the original layout dispatcher out of line in the receivers even though Add Order and Order Delete already had direct branches. Splitting off the other 21 cases put the two common layouts in the packet loop. Both paths still check the length, decode every field and account for every sequence number.

We compared the two versions of `feed::Handler` with the production throughput sink on CPU 3 of the [development VM](#development-measurements). We built each loop in a separate shared object at `-O3 -DNDEBUG`, warmed both and alternated order on identical prebuilt Mold datagrams. Each input had 24 pairs at 12 GiB and another 24 at 3 GiB with library order reversed. We measured thread CPU time per message, including framing and validation, with zero major faults. There was no network, packet planning, sleeping, file I/O or independent verification in these timings.

| Input | Passes per observation | Median paired CPU time change | Faster pairs |
| --- | ---: | ---: | ---: |
| Open, packed | 3 | −6.3% | 34/48 |
| Close, packed | 2 | −14.7% | 39/48 |
| Open, exchange timestamps | 3 | −2.9% | 27/48 |
| Close, exchange timestamps | 2 | −12.8% | 36/48 |
| First 3M, packed | 1 | −6.8% | 37/48 |

Each change is the median of the within-pair percentage changes. Host contention was high and the opening exchange-time case is inconclusive. These results support the small dispatcher split. They cannot establish a change in packet latency or sustained rate.

To exercise the same loop in a Release build, use a slice or a message limit. The probe holds a second copy of the packetized input. Its final three fields are wall ns/message, major faults and thread CPU ns/message.

```sh
cmake --build build --target hot-path
dd if=build/day.itch of=build/close.itch bs=1M skip=8181969927B count=22354929B status=none
taskset -c 3 build/hot-path build/close.itch handle-timed 3
taskset -c 3 build/hot-path build/close.itch clock-timed 3
taskset -c 3 build/hot-path build/day.itch handle-packed 1 3000000
```

**Cost of observation.** The `clock-*` modes use the production monotonic clock and sample store with a fixed nonzero origin. They omit the ingress map and never report a latency distribution. On the same 3 GiB VM we alternated `handle` and `clock` in A B B A order six times, three passes per observation on CPU 3. Across 12 pairs per case, timing every message added a median 24.9 and 25.1 thread CPU ns/message on packed and exchange-grouped opens respectively, and 21.5 ns/message on both closes. These are paired differences with zero major faults. Earlier samples can delay later messages sharing a datagram. We retain full coverage, publish throughput separately with timing off and never subtract the calibration from a percentile.

## Kernel profiling

[KernelLens](https://github.com/arunjo5/KernelLens) reports scheduling and block I/O waits. Use separate CPU profiles for network stack work. With the release tracer built, kernel BTF available and Linux perf installed, run the following on the verified input from the same build.

```sh
export KERNELLENS=/path/to/KernelLens/build/latency-tracer
./bench/profile.sh build/day.itch 50000000 build/profile-packed --rate 20000000 --limit 50000000
dd if=build/day.itch of=build/close.itch bs=1M skip=8181969927B count=22354929B status=none
./bench/profile.sh build/close.itch 1013496 build/profile-close --speed 1
```

The [profile driver](bench/profile.sh) runs one tool at a time, on one path at a time, with decode timing disabled. Each replay is marked unscored. KernelLens attaches to the ready receiver PID before dispatch. Its window includes end-marker drain. Profiles collected before the startup handshake also included the wait for source preparation. After exit the script checks the final cumulative snapshot, histogram totals and probe errors. Perf samples CPU time at 997 Hz and splits reports by task, from send start through final send return or the last decode batch, respectively. A veth peer can run receive work in sender context. Neither task report includes all independent kernel workers. Sample counts do not measure wall-clock packet latency.

Under the [VM configuration above](#development-measurements), these were receiver samples from separate perf trials. UDP used ordinary sockets. AF_XDP used native copy mode. KernelLens at `d2162ce` traced separate replays of the same inputs.

| Input and path | Kernel samples / all | KernelLens scheduler waits | Total wait, ns | Max wait, ns |
| --- | ---: | ---: | ---: | ---: |
| First 50M at requested 20M/s, UDP | 1,598 / 2,493 | 8 | 192,624 | 66,166 |
| First 50M at requested 20M/s, AF_XDP | 2 / 2,492 | 8 | 27,668 | 5,459 |
| Close at original speed, UDP | 792 / 997 | 3 | 30,999 | 20,625 |
| Close at original speed, AF_XDP | 1 / 997 | 6 | 20,666 | 7,833 |

In the packed run, UDP receiver samples included ARM64 syscall entry (`el0_svc`, 499), checksumming (`do_csum`, 127), copying iovecs from userspace (45), UDP dequeue (`__skb_recv_udp`, 42) and copying data to userspace (27). The userspace `recvmmsg` wrapper accounted for another 366. Busy polling includes empty calls. On AF_XDP, 1,886 samples were in the vDSO and the receiver recorded 135,200,410 empty polls. This points to clock reads during polling as a cost to investigate under sustained load. All four KernelLens trials recorded zero block I/O samples. Closing replay missed its pacing budget in every profiling run, so these profiles describe the observed load only.

We repeated both profiles with the new batch counters on the same VM and multicast configuration. In the packed 50M run, 1,542 of 2,483 UDP receiver samples were in the kernel, including 325 in `do_csum` and 236 in `el0_svc`. AF_XDP spent 1,392 of 2,490 samples in the vDSO. During the closing burst, the UDP kernel share was 920 of 1,118 samples and AF_XDP spent 826 of 997 samples in the vDSO. KernelLens reported eight scheduler waits for UDP and ten for AF_XDP during the close, with zero block I/O samples. All profile runs missed pacing. The UDP samples include checksum and syscall work. AF_XDP reads the clock on empty polls, so a high vDSO share can reflect waiting for traffic. It cannot identify a per-packet bottleneck by itself.

A follow-up on the same multicast setup with 3 GiB traced `napi:napi_poll` on the receiving veth during one closing replay per path. Polls reporting 64 work units accounted for 856,960 of 1,010,811 units with native AF_XDP copy and 917,952 of 1,010,813 with XDP pass to UDP. This suggests investigating driver batching on hardware. It does not timestamp when each packet became visible to userspace. Both traces missed pacing.

A diagnostic AF_XDP build counted visible descriptors at the first successful peek after each empty poll. In libxdp 1.4.2 the refreshed producer index minus the first descriptor index gives the count before the application batch cap. Exactly 64 descriptors were visible at 74.7% and 74.8% of transitions in two closing replays. The same count occurred at 0.3% and 0.4% of transitions on the first 3M messages packed at a requested 3M/s. All four runs missed pacing. This distinguishes what the application sees from how many descriptors it chooses to consume. The diagnostic counters stay out of scored builds.

We also tried receive batches of 1, 2, 4 and 8 twice per path on a 3M-message prefix at a requested 10M/s. All 16 trials missed pacing, so we kept eight on both paths. Copying outgoing payloads into contiguous buffers and checking idle time less often showed no reliable advantage under load.

## AF_XDP replay

The [Dallas trials](results/dal10/README.md) left both receiver ceilings open. The socket sender missed its 18M/s schedule even when all messages arrived. We added a second sender, keeping the sender fixed while alternating receivers in each sweep. The Dallas results above all use `sendmmsg`.

### Where the sender spends time

All measurements below are development runs on an Apple M5 Pro running Lima, four ARM64 vCPUs, 14 GiB, Ubuntu 24.04.5, Linux 6.8.0-155-generic, GCC 13.3 Release, libxdp 1.4.2 and libbpf 1.3.0. CPU 2 replays the pinned 12302019 file to CPU 3 over isolated unicast veth, MTU 1500, software checksums. Sender batches cap at 32, receiver batches at eight. TX uses UDP or AF_XDP copy. The sender lab holds RX at polling UDP with XDP detached. [Commands and raw logs](results/sender-vm/README.md) include failures.

1. **Profile the original.** On the first 5M messages at 18M/s, both measured runs of `7442207` dispatched all 104,209 packets within 100 µs of their deadlines. The one-second close had 870 and 3,229 packets over that threshold out of 1,010,803. A separate 997 Hz CPU-clock profile at the close found 100 of 997 samples in `__local_bh_enable_ip` and 69 in `__arch_copy_from_user`. That profiled run had 232,805 late packets. We filter samples to the data interval, exclude setup and never score a profile. A short VM run cannot explain the hardware stall.
2. **Separate packet construction from kernel work.** The [frame builder](src/replay/frame.hpp) caches Ethernet, IPv4 and UDP fields and partial checksum sums. It writes the Mold header and copies the original length-prefixed records once into the selected UMEM frame. IPv4 uses DF, and a computed zero UDP checksum is sent as 0xffff. The original sender keeps its scatter/gather layout. At a requested 38M/s on the first 20M messages, kernel `memmove` still took 119 of 525 AF_XDP TX samples in copy mode. Both senders failed pacing at that target. Hardware zero-copy needs its own test.
3. **Tune against the same schedule.** We tried preparation limits of 32, 8, 8, 32 in order, with two measured trials per sender and workload in each sweep. At 24M/s on the 20M prefix, UDP passed 3/4 with 32 and 1/4 with eight. AF_XDP passed 4/4 and 2/4 respectively. At the close, median AF_XDP p99.9 dispatch lateness over all four runs was 25,855 ns with 32 and 71,807 ns with eight. We kept 32. Repetitions varied substantially, including a separate sweep where both senders missed 32M/s twice.

### Ownership and pacing

- The [shared dispatch loop](src/replay/dispatch.hpp) constructs the next batch and releases only its due prefix. An interrupted or partial socket send advances by the accepted count. A TX wakeup retry only kicks published descriptors. Linux [generic XSK transmission](https://github.com/torvalds/linux/blob/v6.8/net/xdp/xsk.c) can report `EBUSY` on a dropped packet even after completion. We fail that trial. Heartbeats use their own frame so they cannot overwrite prepared packets during a long exchange gap.
- The pinned TX thread touches UMEM before the start barrier. Choose a CPU local to the port and check placement on hardware. The [4096-frame pool](src/replay/tx_frames.hpp) uses 4096-byte chunks. Its free list follows returned addresses, including out-of-order completions. Only the transition from submitted to completed permits reuse. Both the data drain and the final drain after three end markers are bounded. The runner reconciles all submissions and completions with receiver sequence and control counts.
- [AF_XDP TX](src/xdp_replay.cpp) forces the selected mode and checks `XDP_OPTIONS_ZEROCOPY`. For native zero-copy it attaches an FD-owned XDP_PASS program and supplies 8192 disjoint receive frames to the FILL ring. This leaves RX traffic such as ARP with Linux while enabling the driver's XDP rings. The [i40e driver](https://github.com/torvalds/linux/blob/v6.8/drivers/net/ethernet/intel/i40e/i40e_xsk.c) can schedule TX through NAPI. The coordinator checks the link after attach, then TX refreshes both MAC addresses before timing.
- **Dispatch lateness** is the positive difference between the absolute deadline and the clock read just after the send call or descriptor publication and required wakeup. Each packet in a submitted prefix shares one observation. We keep exact threshold counts and maximum, and nearest-rank histogram upper bounds with seven significant bits for p50, p99 and p99.9. These samples are per packet. Decode latency is per message.
- **Completion lateness** uses the first observation of each completed data frame, matched to its own deadline. We check the completion ring during pacing gaps, when preparing a new batch and on drain. It includes polling delay, preemption and driver batching. It can conservatively reject a run. The same stall, late-packet and tail gates apply through completion, including the 100 ppm allowance for p99.9. The 0.1% elapsed-time budget includes the final data drain. Neither timestamp measures wire departure.
- **Arrival shape** is an independent, unscored [XDP entry diagnostic](bench/LINK.md#check-the-offered-traffic). The receiver reconstructs packet deadlines and compares one-millisecond packet counts after aligning the first packet. In the first 20M-message trial at 18M/s, AF_XDP TX produced a peak of 1,204 arrivals against 651 planned. A repeat peaked at 652. The first run also failed dispatch pacing. This test can expose catch-up bursts without synchronized clocks. Constant offsets and motion inside a bin remain invisible.

### Full-day sender checks

Before adding per-packet completion timing we interleaved both senders against the same UDP receiver. All eight measured runs delivered all 268,744,780 messages. Both senders passed twice at 16M/s. At 18M/s one AF_XDP run finished in 14,930,266,647 ns against 14,930,265,556 ns scheduled, yet 158,990 packets were over 100 µs late and the worst dispatch was 81,904,599 ns late. No major sender faults or waits for free frames were recorded. The cause is unresolved. That trial fails regardless of average rate.

With completion timing enabled, both receivers passed the full-day reference check at a requested 10M/s. Each reconstructed 8,251,407,909 bytes and matched 268,744,780 decoded records. Each sender run sampled 5,746,639 data completions, and reconciled 5,746,668 frames including 26 heartbeats and three end markers. Invalid and outstanding descriptors, gaps and duplicates were all zero.

On a separate 20M-message prefix at 5M/s, native XDP entry to post-decode latency in ns was 1,334 / 2,187.5 / 11,812 for UDP pass and 958 / 1,645.5 / 10,063 for AF_XDP redirect in copy mode (p50 / p99 / p99.9, medians of two runs after warm-up). With timing off at 18M/s one of the two trials feeding AF_XDP missed the dispatch stall gate at 1,870,132 ns. The receiver check cannot establish either hardware limit.

## Toronto hardware checks

Two IBM Classic bare-metal hosts in Toronto 4, each with two Xeon Silver 4210 CPUs, Ubuntu 24.04.5, Linux 6.8.0-163-generic, GCC 13.3 Release, libbpf 1.3.0 and libxdp 1.4.2. The private link uses Intel X710-T4 ports (`i40e`, 10 GbE, MTU 1500), one combined queue, 2,048 RX and TX descriptors, fixed 2/20 µs RX/TX moderation and pause off. Each host polls on CPU 6 with queue interrupts on CPU 8, both local to the NIC. Automatic NUMA balancing was off on both hosts. [Commands, settings and logs](results/tor04/README.md) include the rejected runs.

### Did the new sender keep up?

For each sender we observed arrivals independently with native XDP pass into the same UDP receiver. Here are both trials after warm-up on the first 20M messages at 18M/s, with a scheduled peak of 651 packets/ms. Each row lists the two observations in order. These diagnostics have no decode latency scores.

| Sender | Dispatches over 100 µs late | Completions observed over 100 µs late | Peak packets/ms at XDP | Minimum packets shifted between ms bins |
| --- | ---: | ---: | ---: | ---: |
| UDP `sendmmsg`, checksum offload | 192,298 / 188,093 | unavailable | 458 / 462 | 14,331 / 14,849 |
| AF_XDP native zero-copy, software checksums | 0 / 0 | 20 / 6 | 655 / 653 | 1,238 / 1,183 |

The socket sender spread out the load. At the close it took over 1.92 s for a one-second slice. The zero-copy sender met the dispatch and completion criteria at both the open and close. Loss invalidated both arrival histograms for those bursts. At the other extreme, the sparse 500k/s probe saw 1,738 of 1,994 completions more than 100 µs late in each arm despite zero late dispatches and complete delivery. A probe tests the link only. Completion observation includes notification and polling delay. We lack hardware departure timestamps and cannot certify sub-millisecond wire timing.

### Decode latency and delivery

Both receivers matched the independent decoder on all 268,744,780 records at a requested 10M/s in the verification step. The following paired results use the zero-copy sender. Both readers spin and take up to eight datagrams at once. UDP uses `recvmmsg` with a 32 MiB effective buffer. AF_XDP uses native zero-copy redirect with a 16,384-slot RX ring. The timestamp is taken at native XDP entry on the same port for both paths. This excludes everything before the driver invokes XDP, including time waiting for interrupt service. The last timestamp follows each message's decode. One warm-up per path precedes two measured runs per path in mirrored order.

| Full day at 5M messages/s | p50 ns | p99 ns | p99.9 ns |
| --- | ---: | ---: | ---: |
| UDP pass, trials 1 / 2 | 3,234 / 3,255 | 5,161 / 5,124 | 12,581 / 12,415 |
| AF_XDP redirect, trials 1 / 2 | 1,829 / 1,832 | 2,979 / 2,990 | 4,648 / 4,642 |

There were zero dispatches over 100 µs late and 3–6 late completion observations per 5,746,639 data packets in each measured run. These four runs support a comparison on these machines. Two repetitions per arm give little information about variation across machines or days.

Throughput uses separate replays with per-message timing off and XDP detached on UDP RX. At 16M and 18M messages/s both receivers passed. At 20M, 22M and 24M the socket path passed and AF_XDP lost messages. At 20M the two measured AF_XDP trials lost 38,051 and 32,694 messages. The corresponding sender completion counts over 100 µs late were 32 and 8. At 24M even the successful UDP trials had 3,342 and 3,280 late completion observations. These pass the 1% throughput gate but would fail the tighter 100 ppm p99.9 condition for latency. No receiver ceiling follows from a failed point alone.

### Locating the burst loss

Exchange-time replay groups only records with the same timestamp, so the close puts 1,013,496 messages in 1,010,803 data packets. The sample contains no original datagram boundaries. Under this reconstruction both paths reported gaps at the open and close. We withhold latency for both.

Attachment and teardown can reset driver counters. We repeated each burst once per receiver in [a separate diagnostic](results/tor04/counters.py). It reads port counters after attachment, waits three seconds after replay for driver updates, then reads them again before either program detaches. The table includes all control frames. In every row TX submissions, completions, TX port unicast and RX port unicast all agreed. The RX port count minus `xdp_matched` exactly equalled the increase in `rx_missed_errors`.

| Burst and receiver | Frames at both ports | Frames missed before XDP | ITCH messages missing |
| --- | ---: | ---: | ---: |
| Open, UDP pass | 349,245 | 1,305 | 1,358 |
| Open, AF_XDP redirect | 349,245 | 1,597 | 1,607 |
| Close, UDP pass | 1,010,806 | 266,851 | 267,531 |
| Close, AF_XDP redirect | 1,010,806 | 329,960 | 330,735 |

These four runs locate the shortfall at the receiving NIC before XDP. See the [i40e statistics mapping](https://github.com/torvalds/linux/blob/v6.8/drivers/net/ethernet/intel/i40e/i40e_main.c#L920-L927) and [Linux counter definitions](https://docs.kernel.org/networking/statistics.html). They cannot separate driver service time, queue pressure and the arrival pattern. We do not assign every failed full-day trial to this cause.

### CPU profiles on the physical link

We sampled CPU time with perf at 997 Hz in [separate replays](results/tor04/README.md). The sender reports cover the sending thread on CPU 6 from dispatch start through data drain. They exclude file preparation, the receiver, idle time on other cores and interrupt work on CPU 8. Values are kernel samples divided by all samples in that thread. The receiver was always UDP, with XDP pass on the bursts and XDP detached for the packed run.

| Workload | Socket sender | Zero-copy sender |
| --- | ---: | ---: |
| Open | 689 / 995 | 73 / 996 |
| Close | 1,908 / 1,915 | 198 / 996 |
| First 100M messages, 18M/s | 5,118 / 5,538 | 424 / 5,538 |

On the packed run, socket samples included `xas_move_index` (628), `rep_movs_alternative` (455) and `xas_find` (334). With AF_XDP, the IRQ core separately sampled `__xsk_tx_peek_release_desc_batch` 120 times. Moving TX work off the calling thread changes where to look for it. The profile does not measure total cycles saved. Socket TX missed pacing throughout, and zero-copy TX exposed receive loss on both bursts. Only the packed zero-copy profile passed the normal checks.

For the closing burst we also sampled the receiving host with zero-copy TX, native XDP entry stamps and the original 2,048-descriptor configuration. This window starts 50 ms after the coordinator's last RX timer check and ends 900 ms later on the same host. It approximates the middle of the burst. On UDP, 774 of 897 samples on CPU 6 were in the kernel, including 107 in `udp_rmem_release` and 53 in `__skb_recv_udp`. CPU 8 had 87 samples in `__udp_enqueue_schedule_skb` and 49 in `fib_table_lookup`. AF_XDP had 560 kernel samples out of 898 on CPU 6, including 104 in `do_sys_poll` and 102 in `i40e_xsk_wakeup`. That much polling in the kernel motivated a direct bind-flag comparison.

### Who wakes the RX queue?

With `XDP_USE_NEED_WAKEUP`, the receiver checks the FILL flag and calls `poll(0)` when asked. The [i40e RX path](https://github.com/torvalds/linux/blob/v6.8/drivers/net/ethernet/intel/i40e/i40e_xsk.c#L480-L496) can request a wakeup on a refill failure or when two queue indices coincide. A wakeup count alone does not diagnose UMEM starvation. Without the flag the driver handles progress. This changes the RX bind only. TX still uses explicit wakeups and accounts for completions.

We changed one setting at a time and repeated the baseline last. Each row is one unscored trial per cell with the zero-copy sender, identical CPU placement and 2 µs RX moderation unless specified. These are **missing ITCH messages**, including gaps caught before XDP. The burst tests use native XDP pass or redirect. Packed replay uses AF_XDP RX without timestamps.

| Change | UDP open | AF_XDP open | UDP close | AF_XDP close | AF_XDP full day at 24M/s |
| --- | ---: | ---: | ---: | ---: | ---: |
| Baseline | 1,475 | 1,452 | 275,804 | 323,240 | 250,422 |
| 8,160 hardware RX descriptors | 0 | 0 | 305,789 | 316,449 | 163,229 |
| 10 µs RX moderation | 1,257 | 116,289 | 257,982 | 744,160 | 131,680,897 |
| 2,048 userspace RX slots | 1,501 | 2,140 | 253,656 | 322,507 | 231,496 |
| Implicit RX wakeups | 1,397 | 0 | 259,915 | 0 | 0 |
| Baseline restored | 1,413 | 1,535 | 271,068 | 319,845 | 259,974 |

The first packed baseline issued 11,879,476 wakeup calls. The implicit run issued zero, and restoring the original bind brought back 11,868,232. We kept explicit wakeups as the portable default and exposed [implicit RX wakeups](src/xdp/socket.hpp) for zero-copy. We selected the deeper hardware ring for **both** paths because both delivered the opening burst with it. It did not fix the closing burst by itself. The maximum depth is specific to this NIC. The controlled runs screen tuning choices, and only the subsequent paired sweep can establish scores.

### Final paired sweep

We set the receiver's hardware ring to 8,160 descriptors for both paths, enabled implicit wakeups only on AF_XDP RX, and repeated the full-day checks. TX remained native zero-copy. The two transmitters, both BPF programs and standalone UDP receiver were byte-identical to the first builds. Only the AF_XDP receiver executable changed to support selectable wakeups. It also runs the UDP pass latency test. Everything else follows the [Toronto setup](#toronto-hardware-checks). The [checker](results/tor04/check.py) confirms that only CPU 8 accumulated data-queue interrupts and every recorded pause counter was zero. Port snapshots can miss counter resets during teardown.

The following numbers are medians of the two measured runs after warm-up, in ns from native XDP entry to each decoded message. The full day used fixed-rate packing at 5M messages/s. The opening second used the exchange timestamps of 527,644 messages, grouped into 349,242 data packets.

| Workload and receiver | p50 | p99 | p99.9 |
| --- | ---: | ---: | ---: |
| Full day, UDP pass | 3,309 | 5,222.5 | 11,506.5 |
| Full day, AF_XDP redirect | 1,785 | 2,760.5 | 4,717 |
| Open, UDP pass | 5,875.5 | 11,742.5 | 26,672.5 |
| Open, AF_XDP redirect | 1,123 | 3,472.5 | 4,701.5 |

The main gain from tuning was delivery under load. Relative to the first zero-copy TX sweep, AF_XDP p99 at 5M/s improved from 2,984.5 to 2,760.5 ns while p99.9 increased from 4,645 to 4,717 ns. UDP p99 increased from 5,142.5 to 5,222.5 ns while p99.9 fell from 12,498 to 11,506.5 ns. The final configuration changes two settings, so the difference cannot be attributed to either change alone. The measured closing runs lost 308,337 and 304,280 messages on UDP. AF_XDP delivered all 1,013,496 messages on each run. The scorer withheld both latency distributions for that workload.

### Throughput and the remaining constraint

Each rate covers all 268,744,780 messages. A pass requires delivery in warm-up and both measured trials, matching type counts, no gaps, successful timing checks on the measured runs and a clean end of session. Latency stamps are disabled. UDP RX has XDP detached and AF_XDP RX uses native zero-copy redirect. Read the [original](results/tor04/xdp-main.json), [tuned](results/tor04/xdp-tuned.json) and [upper grid](results/tor04/xdp-upper.json) results separately.

| Sender and receiver configuration | Highest passing target, UDP RX | Highest passing target, AF_XDP RX | First rejected target |
| --- | ---: | ---: | --- |
| Socket TX, original RX | 12M/s | 12M/s | 14M/s, late send calls on both paths |
| Zero-copy TX, original RX | 24M/s | 18M/s | AF_XDP RX lost messages at 20M/s. UDP RX passed the whole grid |
| Zero-copy TX, tuned RX | 26M/s | 26M/s | 27M/s, late TX completion observations on both paths |

The original sender grids overlap at 16, 18, 20, 22 and 24M/s. At 16M/s the socket sender exceeded 100 µs on 168,300–172,441 dispatches per measured run. Zero-copy TX had zero late dispatches and 3–14 late completion observations at the same target. The [lower grid](results/tor04/udp-lower.json) brackets the highest passing socket sender target. This is a sender comparison on the Toronto hosts. Dallas used different CPUs.

At 26M/s both receivers delivered all records. The slowest completion-inclusive TX interval across both paths yielded 25,999,981.1 messages/s. The 1% gate permits 57,466 late observations among 5,746,639 data packets. The four measured runs recorded 57,290–57,341, with worst observed lateness of 2.742 ms rounded. At 27M/s the range was 69,066–69,232. All messages arrived but **all four measured trials failed pacing**. Both receiver limits are unknown.

For context, 24M/s recorded 3,276–3,589 late observations and 25M/s recorded 45,321–45,365. The fastest passing point carries more timing distortion. Fixed-rate packing varies the packet rate as message lengths change. A full-day average cannot certify every deadline on a 10 GbE link. Isolating the sender, NIC and wire contributions at the next rate would require hardware timestamps or a faster link. We keep the original pacing criteria and publish the failures.
