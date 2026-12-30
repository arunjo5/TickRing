#pragma once

#include <array>
#include <cstdint>
#include <stdexcept>

namespace replay {

// The kernel returns UMEM addresses, not a promise of in-order completion.
// A frame can be prepared without having been submitted (e.g. a future deadline).
class TxFrames {
public:
    static constexpr unsigned slots = 4096;
    static constexpr unsigned stride = 4096;

    TxFrames() {
        for (unsigned i = 0; i < slots; ++i) free_[i] = slots - 1 - i;
    }

    [[nodiscard]] bool empty() const { return available_ == 0; }
    [[nodiscard]] std::uint64_t submitted() const { return submitted_; }
    [[nodiscard]] std::uint64_t completed() const { return completed_; }
    [[nodiscard]] std::uint64_t outstanding() const { return submitted_ - completed_; }
    [[nodiscard]] bool idle() const { return available_ == slots && !outstanding(); }

    [[nodiscard]] unsigned acquire(std::int64_t due_ns = -1) {
        if (empty()) throw std::runtime_error("no free TX frames");
        const auto slot = free_[--available_];
        state_[slot] = State::prepared;
        due_[slot] = due_ns;
        return slot * stride;
    }

    void publish(std::uint64_t address) {
        transition(address, State::prepared, State::submitted);
        ++submitted_;
    }

    std::int64_t complete(std::uint64_t address) {
        transition(address, State::submitted, State::free);
        free_[available_++] = static_cast<unsigned>(address / stride);
        ++completed_;
        return due_[address / stride];
    }

private:
    enum class State : std::uint8_t { free, prepared, submitted };
    std::array<State, slots> state_{};
    std::array<unsigned, slots> free_;
    std::array<std::int64_t, slots> due_{};  // -1 for controls and unpaced replay
    unsigned available_ = slots;
    std::uint64_t submitted_ = 0, completed_ = 0;

    void transition(std::uint64_t address, State from, State to) {
        const auto slot = address / stride;
        if (address % stride || slot >= slots || state_[slot] != from) [[unlikely]] {
            throw std::runtime_error("invalid TX frame ownership");
        }
        state_[slot] = to;
    }
};

}  // namespace replay
