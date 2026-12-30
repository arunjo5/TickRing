#include "replay/tx_frames.hpp"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <random>
#include <source_location>

namespace {

using replay::TxFrames;

void check(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) {
        std::cerr << where.file_name() << ':' << where.line() << ": TX frame ownership check failed\n";
        std::exit(EXIT_FAILURE);
    }
}

void rejects(auto run, std::source_location where = std::source_location::current()) {
    try {
        run();
    } catch (const std::runtime_error&) {
        return;
    }
    check(false, where);
}

void invalid_transitions() {
    TxFrames frames;
    check(frames.idle() && !frames.empty());
    rejects([&] { frames.publish(0); });
    rejects([&] { frames.complete(0); });

    const auto address = frames.acquire();
    check(!frames.idle() && frames.outstanding() == 0);
    rejects([&] { frames.complete(address); });  // Prepared, still waiting for its deadline.
    const std::uint64_t bad[]{address + 1, TxFrames::slots * TxFrames::stride,
                              (std::uint64_t{1} << 32) + address, UINT64_MAX};
    for (auto a : bad) rejects([&] { frames.publish(a); });
    frames.publish(address);
    rejects([&] { frames.publish(address); });
    for (auto a : bad) rejects([&] { frames.complete(a); });
    check(frames.submitted() == 1 && frames.outstanding() == 1);
    frames.complete(address);
    rejects([&] { frames.complete(address); });
    rejects([&] { frames.publish(address); });
    check(frames.idle() && frames.completed() == 1);
}

void recycle() {
    TxFrames frames;
    std::array<unsigned, TxFrames::slots> addresses;
    std::mt19937 random(42);
    for (unsigned cycle = 1; cycle <= 8; ++cycle) {
        std::array<bool, TxFrames::slots> seen{};
        for (auto& a : addresses) {
            a = frames.acquire();
            const auto slot = a / TxFrames::stride;
            check(a % TxFrames::stride == 0 && slot < seen.size() && !seen[slot]);
            seen[slot] = true;
            frames.publish(a);
        }
        check(frames.empty() && frames.outstanding() == addresses.size());
        rejects([&] { (void)frames.acquire(); });

        // Complete a middle descriptor first. Only that address may be reused.
        const auto middle = addresses[addresses.size() / 2];
        frames.complete(middle);
        check(!frames.empty() && frames.acquire() == middle);
        check(frames.empty() && frames.outstanding() == addresses.size() - 1);
        rejects([&] { frames.complete(middle); });
        frames.publish(middle);
        std::shuffle(addresses.begin(), addresses.end(), random);
        for (auto a : addresses) frames.complete(a);
        check(frames.idle() && !frames.empty());
        check(frames.submitted() == (addresses.size() + 1) * cycle && frames.completed() == frames.submitted());
    }
}

}  // namespace

int main() {
    TxFrames pending;
    const auto slow = pending.acquire(123), fast = pending.acquire(456), control = pending.acquire();
    for (auto offset : {slow, fast, control}) pending.publish(offset);
    check(pending.complete(fast) == 456);
    check(pending.complete(control) == -1);
    check(pending.complete(slow) == 123 && pending.idle());
    invalid_transitions();
    recycle();
}
