#pragma once

#include "mold/packet.hpp"

#include <algorithm>
#include <cstdint>
#include <map>

namespace mold {

// An end marker must name the known end of the replay. A shorter
// session would close the tracker before the remaining packets arrive.
[[nodiscard]] inline bool within_replay(const Header& header, std::uint64_t final) noexcept {
    if (header.count == end_of_session) return header.sequence == final;
    return header.sequence <= final && header.count <= final - header.sequence;
}

enum class Observation { in_order, gap, late, duplicate, overlap, wrong_session, invalid };

// One replay session, numbered from message 1. Track the next sequence above
// all advertised ranges and keep only the holes below it. In-order packets
// never touch the map. Counters are in messages unless otherwise indicated.
class SequenceTracker {
public:
    explicit SequenceTracker(Session session) : session_(session) {}

    Observation observe(const Header& header) {
        if (header.session != session_) return reject(Observation::wrong_session);

        const bool eos = header.count == end_of_session;
        const auto first = header.sequence;
        const auto end = first + (eos ? 0u : header.count);
        if (first == 0 || end < first) return reject(Observation::invalid);

        // End markers can repeat. A delayed datagram may still fill a hole
        // below the final sequence, but cannot extend the closed session.
        if (ended_ && (end > next_ || header.count == 0)) return reject(Observation::invalid);
        if (first == end) {
            if (first < next_ || (eos && first == 1)) return reject(Observation::invalid);
            ended_ = eos;
        }

        if (first == next_) [[likely]] {
            next_ = end;
            return Observation::in_order;
        }
        if (first > next_) {
            holes_.emplace_hint(holes_.end(), first, next_);
            missing_ += first - next_;
            ++gaps_;
            next_ = end;
            return Observation::gap;
        }

        // A packet can contain previously missing, duplicate and new messages.
        const auto old_end = std::min(next_, end);
        const auto recovered = fill(first, old_end);
        missing_ -= recovered;
        late_ += recovered;
        const auto repeated = old_end - first - recovered;
        duplicates_ += repeated;
        next_ = std::max(next_, end);
        if (recovered == header.count) return Observation::late;
        if (repeated == header.count) return Observation::duplicate;
        return Observation::overlap;
    }

    [[nodiscard]] std::uint64_t next() const noexcept { return next_; }
    [[nodiscard]] std::uint64_t missing() const noexcept { return missing_; }
    [[nodiscard]] std::uint64_t duplicates() const noexcept { return duplicates_; }
    [[nodiscard]] std::uint64_t late() const noexcept { return late_; }
    [[nodiscard]] std::uint64_t gaps() const noexcept { return gaps_; }  // Forward jumps.
    [[nodiscard]] std::uint64_t errors() const noexcept { return errors_; }  // Rejected packets.
    [[nodiscard]] bool ended() const noexcept { return ended_; }
    [[nodiscard]] bool clean() const noexcept {
        return ended_ && gaps_ == 0 && duplicates_ == 0 && errors_ == 0;
    }

private:
    Observation reject(Observation reason) noexcept {
        ++errors_;
        return reason;
    }

    // Key each [begin, end) hole by its exclusive end. upper_bound skips
    // every hole entirely to the left. Keep any uncovered prefix and suffix.
    std::uint64_t fill(std::uint64_t first, std::uint64_t end) {
        std::uint64_t recovered = 0;
        auto it = holes_.upper_bound(first);
        while (it != holes_.end() && it->second < end) {
            const auto [right, left] = *it;
            recovered += std::min(right, end) - std::max(left, first);
            if (left < first) holes_.emplace_hint(it, first, left);
            if (right > end) {
                it->second = end;
                break;
            }
            it = holes_.erase(it);
        }
        return recovered;
    }

    Session session_;
    bool ended_ = false;
    std::uint64_t next_ = 1;
    std::uint64_t missing_ = 0;
    std::uint64_t duplicates_ = 0;
    std::uint64_t late_ = 0;
    std::uint64_t gaps_ = 0;
    std::uint64_t errors_ = 0;
    std::map<std::uint64_t, std::uint64_t> holes_;
};

}  // namespace mold
