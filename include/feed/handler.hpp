#pragma once

#include "itch/decode.hpp"
#include "mold/sequence.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <stdexcept>

namespace feed {

using Bytes = std::span<const std::byte>;

// One ordered MoldUDP64 stream. The transport owns the buffers. No span or
// message reference may outlive the synchronous callback.
class Handler {
public:
    Handler(mold::Session session, std::uint64_t expected)
        : sequence_(session), final_(expected + 1) {
        if (expected == 0 || final_ == 0) throw std::invalid_argument("invalid message count");
    }

    void packet(Bytes bytes, auto&& consume) {
        // Fold ITCH layout validation into the framing pass. A bad last
        // record must not publish a valid prefix or advance the sequence.
        const auto header = mold::parse_checked(bytes, [](Bytes body) {
            return !body.empty() && itch::wire_size(body.front()) == body.size();
        });
        if (!header) {
            ++malformed;
            return;
        }
        const auto count = header->count == mold::end_of_session ? 0u : header->count;
        if (header->sequence > final_ || count > final_ - header->sequence) {
            ++malformed;
            return;
        }

        const auto next = sequence_.next();
        const auto seen = sequence_.observe(*header);
        // A gap or overlap invalidates the trial. Keep decoding fresh data
        // in sequence, including an overlap's previously unseen suffix.
        std::size_t skip = 0;
        if (seen == mold::Observation::overlap) [[unlikely]] {
            if (sequence_.next() == next) return;
            skip = static_cast<std::size_t>(next - header->sequence);
        } else if (seen != mold::Observation::in_order && seen != mold::Observation::gap) {
            return;
        }
        if (header->count == mold::end_of_session) {
            ++end_markers;
            return;
        }
        if (header->count == 0) {
            ++heartbeats;
            return;
        }
        ++data_packets;
        // Ingress timestamps are keyed by the packet's original first sequence.
        if constexpr (requires { consume.begin_packet(header->sequence); }) consume.begin_packet(header->sequence);
        auto sequence = header->sequence + skip;
        mold::for_each_message(bytes, [&](Bytes payload) {
            const auto error = itch::decode(payload, [&](const auto& message) {
                consume(message, payload, sequence);
                ++by_type[static_cast<unsigned char>(message.type)];
                ++messages;
            });
            // The same layouts drive both passes. Reject any future decoder
            // validation failure even if the type and length were correct.
            if (error != itch::Error::none) ++malformed;
            ++sequence;
        }, skip);
    }

    [[nodiscard]] const mold::SequenceTracker& sequence() const { return sequence_; }
    [[nodiscard]] std::uint64_t missing() const {
        return sequence_.missing() + (final_ - sequence_.next());
    }
    [[nodiscard]] bool clean() const {
        return sequence_.clean() && malformed == 0 && messages == final_ - 1;
    }

    std::array<std::uint64_t, 256> by_type{};
    std::uint64_t messages = 0, data_packets = 0, malformed = 0, heartbeats = 0, end_markers = 0;

private:
    mold::SequenceTracker sequence_;
    std::uint64_t final_;
};

}  // namespace feed
