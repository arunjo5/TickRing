#pragma once

#include "../round_trip.hpp"
#include "feed/handler.hpp"

#include <algorithm>
#include <cstring>
#include <ctime>
#include <iostream>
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

struct Verify {
    feed::Bytes remaining;
    std::uint64_t matched = 0, next = 1;
    bool failed = false;

    void operator()(const auto& message, feed::Bytes payload, std::uint64_t sequence) {
        if (failed) return;
        // The reference was validated before bind. Require the same record
        // boundary, raw bytes and independent reconstruction from fields.
        const auto size = payload.size();
        if (sequence != next || remaining.size() < size + 2 ||
            mold::detail::load<std::uint16_t>(remaining.data()) != size ||
            std::memcmp(remaining.data() + 2, payload.data(), size) != 0 ||
            !audit::matches_wire(message, payload)) {
            failed = true;
            return;
        }
        ++next;
        matched += size + 2;
        remaining = remaining.subspan(size + 2);
    }
};

// Exact nearest-rank selection after the socket is drained. No sorting or
// allocation during reception. Each message inherits its datagram's RX time.
class Latency {
public:
    explicit Latency(std::size_t count) : samples_(count) {}

    std::uint64_t arrival_ns = 0;

    void operator()(const auto& message, feed::Bytes, std::uint64_t) {
        materialize(message);
        timespec now;
        if (::clock_gettime(CLOCK_REALTIME, &now) != 0) throw std::runtime_error("clock_gettime");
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
        if (!valid || !complete()) return;
        std::cout << "p50_ns " << percentile(500) << "\np99_ns " << percentile(990)
                  << "\np999_ns " << percentile(999) << '\n';
    }

private:
    std::uint64_t percentile(std::size_t permille) {
        const auto rank = (used_ / 1000) * permille + ((used_ % 1000) * permille + 999) / 1000;
        auto* value = samples_.data() + rank - 1;
        std::nth_element(samples_.data(), value, samples_.data() + used_);
        return *value;
    }

    std::vector<std::uint64_t> samples_;
    std::size_t used_ = 0, invalid_ = 0;
};

}  // namespace udp
