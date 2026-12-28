#pragma once

#include "../reference.hpp"
#include "../round_trip.hpp"
#include "feed/handler.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <iostream>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace udp {

// Identical materialization boundary to the CPU-only probe. The compiler
// must produce every field even when the consumer records only type counts.
inline void materialize(const auto& message) {
    asm volatile("" : : "m"(message));
}

struct Throughput {
    void operator()(const auto& message, feed::Bytes, std::uint64_t) const { materialize(message); }
};

// Only verification runs map a file or call the independent decoder. Stop
// matching on the first error but leave the feed handler counting packets.
class Verify {
public:
    Verify(feed::Bytes file, std::uint64_t expected) : remaining_(reference::prefix(file, expected)) {}

    void operator()(const auto& message, feed::Bytes payload, std::uint64_t sequence) {
        if (!error_.empty()) return;
        if (sequence != records_ + 1) {
            error_ = "sequence";
            return;
        }
        const auto size = payload.size();
        if (remaining_.size() < size + 2 ||
            256u * std::to_integer<unsigned>(remaining_[0]) + std::to_integer<unsigned>(remaining_[1]) != size) {
            error_ = "length";
            return;
        }
        const auto original = remaining_.subspan(2, size);
        if (std::memcmp(original.data(), payload.data(), size) != 0) {
            error_ = "payload";
            return;
        }
        // Decode from the original file at this sequence, independently of
        // how the receiver interpreted the packet. Never compare object padding.
        const auto expected = reference::decode(original);
        const auto* value = std::get_if<std::remove_cvref_t<decltype(message)>>(&expected);
        if (!value || *value != message) {
            error_ = "fields";
            return;
        }
        if (!audit::matches_wire(message, payload)) {
            error_ = "round_trip";
            return;
        }
        ++records_;
        matched_ += size + 2;
        remaining_ = remaining_.subspan(size + 2);
    }

    [[nodiscard]] std::uint64_t records() const { return records_; }
    [[nodiscard]] std::size_t matched() const { return matched_; }
    [[nodiscard]] std::string_view error() const {
        if (error_.empty() && !remaining_.empty()) return "incomplete";
        return error_;
    }

private:
    feed::Bytes remaining_;
    std::string_view error_;
    std::uint64_t records_ = 0;
    std::size_t matched_ = 0;
};

// One bin per nanosecond through 31 ns. Each doubling after that adds
// 16 equal bins, keeping the leading one and the next four bits of each
// sample. Inclusive bounds also represent the bin ending at UINT64_MAX.
inline void write_latency_histogram(std::ostream& out, std::span<const std::uint64_t> samples) {
    std::array<std::uint64_t, 32 + (64 - 5) * 16> counts{};
    for (const auto ns : samples) {
        const auto bits = static_cast<unsigned>(std::bit_width(ns));
        const auto shift = bits > 5 ? bits - 5 : 0;
        ++counts[16 * shift + (ns >> shift)];
    }
    for (std::size_t i = 0; i < counts.size(); ++i) {
        if (!counts[i]) continue;
        const auto shift = i < 32 ? 0 : i / 16 - 1;
        const auto lo = static_cast<std::uint64_t>(i - 16 * shift) << shift;
        const auto hi = lo + ((std::uint64_t{1} << shift) - 1);
        out << "latency_bin_ns " << lo << ' ' << hi << ' ' << counts[i] << '\n';
    }
}

// Exact nearest-rank selection after the socket is drained. No sorting or
// allocation during reception. Each message inherits its datagram's RX time.
template<clockid_t ClockId>
class TimedDecode {
public:
    explicit TimedDecode(std::size_t count) : samples_(count) {}

    std::uint64_t arrival_ns = 0;

    void operator()(const auto& message, feed::Bytes, std::uint64_t) {
        materialize(message);
        timespec now;
        if (::clock_gettime(ClockId, &now) != 0) throw std::runtime_error("clock_gettime");
        const auto ns = static_cast<std::uint64_t>(now.tv_sec) * 1000000000 +
                        static_cast<std::uint64_t>(now.tv_nsec);
        if (arrival_ns == 0 || ns < arrival_ns || used_ == samples_.size()) [[unlikely]] {
            ++invalid_;
            return;
        }
        samples_[used_++] = ns - arrival_ns;
    }

    [[nodiscard]] bool complete() const { return invalid_ == 0 && used_ == samples_.size(); }

    void report(bool valid) {
        std::cout << "latency_samples " << used_ << "\ntimestamp_errors " << invalid_ << '\n';
        if (!valid || !used_ || !complete()) return;
        // Query ranks in ascending order. nth_element already partitioned
        // everything below the last rank. Keep that rank in the range so
        // coincident percentiles also work on small samples.
        auto* first = samples_.data();
        const auto percentile = [&](std::size_t permille) {
            const auto rank = (used_ / 1000) * permille + ((used_ % 1000) * permille + 999) / 1000;
            auto* value = samples_.data() + rank - 1;
            std::nth_element(first, value, samples_.data() + used_);
            first = value;
            return *value;
        };
        std::cout << "p50_ns " << percentile(500) << "\np99_ns " << percentile(990)
                  << "\np999_ns " << percentile(999) << '\n';
        write_latency_histogram(std::cout, samples_);
    }

private:
    std::vector<std::uint64_t> samples_;
    std::size_t used_ = 0, invalid_ = 0;
};

using Latency = TimedDecode<CLOCK_REALTIME>;

}  // namespace udp
