#pragma once

#include <cstdint>
#include <iostream>
#include <vector>

namespace feed {

// Unscored diagnostic. Independently reconstruct each datagram deadline
// from the received ITCH timestamp or the packet's last message number.
// Align the two streams at their first packet, never subtract host clocks.
class Ingress {
    struct Bin { std::uint64_t planned = 0, observed = 0; };
    std::vector<Bin> bins_;
    std::uint64_t rate_, first_ns_ = 0, first_due_ = 0, stamp_ = 0;
    std::uint64_t arrival_ = 0, messages_ = 0, samples_ = 0, errors_ = 0;
    bool pending_ = false;
    static constexpr auto ms = 1'000'000u;

    void finish_packet() {
        if (pending_) { ++errors_; return; }
        // For fixed rates, match the sender's round-up to whole nanoseconds
        // without floating point. Reject inputs outside this diagnostic's range.
        if (rate_ && messages_ > UINT64_MAX / 1'000'000'000) { ++errors_; return; }
        const auto units = messages_ * 1'000'000'000;
        const auto due = rate_ ? units / rate_ + (units % rate_ != 0) : stamp_;
        if (!samples_) {
            first_ns_ = arrival_;
            first_due_ = due;
        }
        const auto planned = (due - first_due_) / ms;
        const auto observed = (arrival_ - first_ns_) / ms;
        if (planned >= bins_.size() || observed >= bins_.size()) {
            ++errors_;
            return;
        }
        ++bins_[planned].planned;
        ++bins_[observed].observed;
        ++samples_;
    }

public:
    explicit Ingress(std::uint64_t rate) : bins_(120000), rate_(rate) {}

    void begin(std::uint64_t sequence, std::uint64_t ns) {
        if (arrival_) finish_packet();
        if (!ns || ns < arrival_ || sequence != messages_ + 1) ++errors_;
        arrival_ = ns;
        pending_ = true;
    }

    void operator()(const auto& message, auto, std::uint64_t sequence) {
        if (pending_) stamp_ = message.header.timestamp_ns;
        if (sequence != ++messages_ || (!rate_ && stamp_ != message.header.timestamp_ns)) ++errors_;
        pending_ = false;
    }

    bool complete() const { return samples_ && !errors_; }

    void report(bool valid) {
        if (arrival_) finish_packet();
        std::cout << "unscored_profile ingress\ningress_samples " << samples_
                  << "\ningress_errors " << errors_ << '\n';
        if (!valid || !complete()) return;
        for (std::size_t i = 0; i < bins_.size(); ++i) {
            const auto [planned, observed] = bins_[i];
            if (planned || observed) {
                std::cout << "ingress_bin_ms " << i << ' ' << planned << ' ' << observed << '\n';
            }
        }
    }
};

}  // namespace feed
