#include "receive/sinks.hpp"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <iostream>
#include <numeric>
#include <random>
#include <sstream>

namespace {
std::uint64_t now_ns;

void check(bool condition) {
    if (!condition) {
        std::cerr << "latency report mismatch\n";
        std::exit(EXIT_FAILURE);
    }
}

void test_histogram_limits() {
    // Hit both ends of every bin, including intervals beyond the range
    // reachable by subtracting a nonzero timestamp from the mock clock.
    std::vector<std::uint64_t> samples;
    std::ostringstream expected, actual;
    std::uint64_t lo = 0, width = 1;
    for (;;) {
        const auto hi = lo + (width - 1);
        samples.push_back(lo);
        samples.push_back(hi);
        expected << "latency_bin_ns " << lo << ' ' << hi << " 2\n";
        if (hi == UINT64_MAX) break;
        lo = hi + 1;
        if (lo / width == 32) width *= 2;
    }
    std::reverse(samples.begin(), samples.end());
    udp::write_latency_histogram(actual, samples);
    check(actual.str() == expected.str());
}
}  // namespace

// Substitute the clock at link time only in this test. Exercise the actual
// callback without scheduler jitter or an extra branch in the receive path.
extern "C" int __wrap_clock_gettime(clockid_t clock, timespec* out) {
    check(clock == CLOCK_REALTIME);
    out->tv_sec = static_cast<time_t>(now_ns / 1000000000);
    out->tv_nsec = static_cast<long>(now_ns % 1000000000);
    return 0;
}

int main() {
    test_histogram_limits();
    std::mt19937 random(33);
    std::ostringstream actual, expected;
    auto* output = std::cout.rdbuf(actual.rdbuf());
    for (const auto n : {1u, 2u, 99u, 100u, 101u, 999u, 1000u, 1001u}) {
        // Exceed the range of a 32-bit interval and cross a second boundary.
        constexpr std::uint64_t base = 5000000000;
        udp::Latency sink(n);
        sink.arrival_ns = 1700000000999999999ULL;
        std::vector<std::uint64_t> intervals(n);
        std::iota(intervals.begin(), intervals.end(), base);
        std::shuffle(intervals.begin(), intervals.end(), random);
        for (auto interval : intervals) {
            now_ns = sink.arrival_ns + interval;
            sink(interval, {}, 0);
        }
        check(sink.complete());
        sink.report(true);
        // For a consecutive range the rank can be counted down from its max.
        const auto last = base + n - 1;
        expected << "latency_samples " << n << "\ntimestamp_errors 0\np50_ns " << last - n / 2
                 << "\np99_ns " << last - n / 100 << "\np999_ns " << last - n / 1000
                 << "\nlatency_bin_ns 4831838208 5100273663 " << n << '\n';
    }
    // Thousands of equal timestamps can straddle each partition. Compare
    // against a full sort and make sure a second report is identical.
    std::vector<std::uint64_t> tied(10001);
    udp::Latency repeated(tied.size());
    repeated.arrival_ns = 1;
    for (auto& interval : tied) {
        interval = random() % 500;
        now_ns = repeated.arrival_ns + interval;
        repeated(interval, {}, 0);
    }
    std::sort(tied.begin(), tied.end());
    for (int i = 0; i < 2; ++i) {
        repeated.report(true);
        expected << "latency_samples 10001\ntimestamp_errors 0\np50_ns " << tied[5000]
                 << "\np99_ns " << tied[9900] << "\np999_ns " << tied[9990] << '\n';
        // Count by searching the sorted data, independently of bin indexing.
        auto first = tied.begin();
        for (std::uint64_t lo = 0; first != tied.end();) {
            const auto width = std::max(std::uint64_t{1}, std::bit_floor(lo) / 16);
            const auto hi = lo + width - 1;
            const auto next = std::upper_bound(first, tied.end(), hi);
            if (next != first) expected << "latency_bin_ns " << lo << ' ' << hi << ' ' << next - first << '\n';
            first = next;
            lo = hi + 1;
        }
    }
    // Clean timestamps cannot rescue a failed transport or a missing tail.
    repeated.report(false);
    expected << "latency_samples 10001\ntimestamp_errors 0\n";
    udp::Latency incomplete(2);
    incomplete.arrival_ns = now_ns;
    incomplete(1, {}, 0);
    incomplete.report(true);
    expected << "latency_samples 1\ntimestamp_errors 0\n";
    udp::Latency invalid(1);
    invalid.arrival_ns = now_ns + 1;
    invalid(1, {}, 0);
    invalid.arrival_ns = 0;
    invalid(1, {}, 0);
    check(!invalid.complete());
    invalid.report(true);
    expected << "latency_samples 0\ntimestamp_errors 2\n";
    std::cout.rdbuf(output);
    check(actual.str() == expected.str());
}
