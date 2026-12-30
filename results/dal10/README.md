# Dallas 10 replay evidence

Two bare-metal servers, one private 10 GbE flow. Each sweep uses the same receiver, NIC, queue and CPU for both paths. See [hardware and interpretation](../../DESIGN.md#dallas-hardware-checks). To recompute the published decisions from the archived logs on any machine with Python 3.10+, run from the repository root

```sh
python3 results/dal10/check.py
```

This checks the logged counters, order, matched coalescing reports and scores with the project's scorer. The test for identical decoding is separate and runs on the receiving machine before each sweep.

| Run | Evidence | Purpose |
| --- | --- | --- |
| Initial probe | [Logs](probe1.tar.gz) | Native XDP pass and zero-copy redirect |
| First sweep | [Scores](paired.json) · [Logs](paired.tar.gz) | Exchange-time slices, 10M/s latency, 10/20/21/23M/s throughput |
| Refined sweep | [Scores](refined.json) · [Logs](refined.tar.gz) | 5M/s latency, 12/14/16/18M/s throughput |
| Blocking probe | [Logs](blocking.tar.gz) | Batch one, timed out on AF_XDP, no scores |
| NUMA follow-up | [Scores](fixed.json) · [Logs](fixed.tar.gz) · [Setting](numa.log) | Automatic balancing disabled on RX, 5M/s latency and 16M/s throughput |
| CPU profiling | [Reports and counters](profile.tar.gz) | Separate unscored runs with perf |

Each sweep archive contains a manifest, the two hosts' settings, per-trial logs and histograms, compressed NIC and IRQ snapshots, recorded commands and a summary. Trial zero is a warm-up except for the probe and reference verification. The addresses in commands and the example link file are replaced with `10.42.0.1` and `10.42.0.2`. The manifest retains the original link file hash. The measured checkout was `08a3fde` with local changes to `bench/compare.py`, `bench/link.py` and `tests/compare_test.py`. The receiver and sender sources were unchanged. Binary and harness hashes are in the manifests.

## Repeat on two hosts

Follow [link setup](../../bench/LINK.md) and use the same uncompressed day on both hosts. The link file in each archive shows the layout. Adjust addresses, device names, paths and SSH alias. Use native `zero-copy`, queue 0, source port 18001 and `rx.restore_coalescing` enabled. The fixed timers matter on this driver ([attachment test](timers.txt)).

Both hosts used one combined queue, RX/TX descriptor counts of 2,048, adaptive moderation off, RX/TX timers of 2/20 µs, pause disabled, MTU 1,500 and TX checksum offload. We ran the application on CPU 6 and pinned the queue interrupt to CPU 8 on NUMA node 0. We stopped irqbalance and selected the performance governor on CPUs 6 and 8 and their SMT siblings 54 and 56. Match physical topology on other hosts and avoid using the management NIC.

The initial and refined sweeps used the stock receiver NUMA policy. For the follow-up only, temporarily set `kernel.numa_balancing=0` on a dedicated receiver. Record the prior value with `sysctl -n kernel.numa_balancing` and restore it afterward. The coordinator does not change this machine-wide setting. Run from the receiver with a fresh output directory for each experiment.

```sh
run_day() {
    out=$1
    shift
    ./bench/compare.py build/day.itch "build/$out" --link build/link.json --tx-cpu 6 --rx-cpu 6 "$@"
}
# With automatic balancing enabled. A rejected point returns a nonzero status.
run_day paired --rates 10000000 20000000 21000000 23000000
run_day refined --latency paced --latency-rate 5000000 --rates 12000000 14000000 16000000 18000000
# With automatic balancing disabled on RX only.
run_day fixed --latency paced --latency-rate 5000000 --verify-rate 10000000 --rates 16000000
```

The faster verification in the follow-up reduces setup time. All verification, hashing and file preparation are outside measurement. Both latency passes still use 5M messages/s. The follow-up repeats the highest previously passing rate only.

## Diagnostics

Use an account with system-wide perf access and the same management SSH alias. The [profile script](../../bench/profile-link.sh) measures the first 50M messages without per-message timestamps. The [trace script](trace.sh) captures scheduler events and CPU samples with latency instrumentation. It assumes the Dallas CPU layout and uses the first and last decoded batches to bound each analysis. Keep raw system-wide traces local. The archive includes the text reports, receiver counters, off-CPU intervals and timestamps of samples in two page-table functions. The first two traces used the same perf events and a first version of the script. Their `.pte.tsv` files were extracted afterward from the saved events. The last two runs also record the sysctl value and extract those samples directly.

```sh
TX_CPU=6 RX_CPU=6 IRQ_CPU=8 RATE=10000000 bash bench/profile-link.sh build/profile build/link.json
COUNT=50000000 bash results/dal10/trace.sh build/sampling
bash results/dal10/trace.sh build/sampling-day
# On the dedicated receiver with automatic balancing off
bash results/dal10/trace.sh build/sampling-off
# After restoring the original policy
bash results/dal10/trace.sh build/sampling-restored
```

The [CPU calibration](cpu.log) exercises the shared decoder on prebuilt packets. The [packet schedule](schedule.txt) uses the original exchange deadlines or the fixed-rate packing plan. Its 10 GbE serialization calculation models an idle link and excludes control frames.

```sh
CPU=6 bash results/dal10/cpu.sh
c++ -O3 -std=c++20 -Isrc -Iinclude results/dal10/schedule.cpp -o build/schedule
build/schedule build/day.itch
```
