#include "replay/plan.hpp"

#include <array>
#include <cstdlib>
#include <iostream>
#include <source_location>
#include <stdexcept>

namespace {

using replay::Mode;

void check(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) {
        std::cerr << where.file_name() << ':' << where.line() << ": replay plan check failed\n";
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

// Five length-prefixed System Events. The last two timestamps cross the
// low 32-bit boundary and include a gap of more than eight seconds.
constexpr char input[] =
    "\x00\x0cS\0\0\0\0\x01\x02\xff\xff\xff\xfeO"
    "\x00\x0cS\0\0\0\0\x01\x02\xff\xff\xff\xfeS"
    "\x00\x0cS\0\0\0\0\x01\x02\xff\xff\xff\xfeQ"
    "\x00\x0cS\0\0\0\0\x01\x03\x00\x00\x00\x03M"
    "\x00\x0cS\0\0\0\0\x01\x04\xff\xff\xff\xff" "E";
const auto file = std::as_bytes(std::span{input, sizeof(input) - 1});

void expect(replay::Packetizer& plan, std::size_t first, std::size_t count, std::int64_t due) {
    check(!plan.empty());
    const auto packet = plan.next();
    check(packet.sequence == first && packet.count == count && packet.due_ns == due);
    check(packet.blocks.data() == file.data() + (first - 1) * 14);
    check(packet.blocks.size() == count * 14);
}

}  // namespace

int main() {
    // Exactly two blocks fit. Split the opening burst but never pack a later
    // timestamp early, even when it would fill the spare room.
    const auto source = replay::inspect(file, 48);
    check(source.messages == 5 && source.first_ns == 0x0102fffffffeULL);
    check(source.last_ns == 0x0104ffffffffULL);
    replay::Packetizer timed(source, {Mode::exchange_time, 1.5});
    expect(timed, 1, 2, 0);
    expect(timed, 3, 1, 0);
    expect(timed, 4, 1, 4);
    expect(timed, 5, 1, 5'726'623'062);
    check(timed.empty());

    // One byte less forces single-message packets. Three sends at 3/s must
    // end at exactly one second despite the repeating fractional interval.
    const auto prefix = replay::inspect(file, 47, 3, Mode::fixed_rate);
    check(prefix.messages == 3 && prefix.first_ns == prefix.last_ns);
    replay::Packetizer fixed(prefix, {Mode::fixed_rate, 3});
    expect(fixed, 1, 1, 333'333'334);
    expect(fixed, 2, 1, 666'666'667);
    expect(fixed, 3, 1, 1'000'000'000);
    check(fixed.empty());

    const auto plan = replay::inspect(file, 48, 0, Mode::fixed_rate);
    check(source.packed.empty() && plan.packed.size() == 3);
    replay::Packetizer packed(plan, {Mode::fixed_rate, 4});
    expect(packed, 1, 2, 500'000'000);
    expect(packed, 3, 2, 1'000'000'000);
    expect(packed, 5, 1, 1'250'000'000);
    check(packed.empty());
    const auto single = replay::inspect(file, 90, 0, Mode::unlimited);
    replay::Packetizer unlimited(single, {Mode::unlimited});
    expect(unlimited, 1, 5, 0);
    check(unlimited.empty());

    rejects([] { replay::inspect({}, 48); });
    rejects([] { replay::inspect(file, 33); });
    rejects([] { replay::inspect(file, 48, 6); });
    rejects([] { replay::inspect(file.first(15), 48); });
    rejects([] { replay::inspect(file.first(27), 48); });
    // A false length with the correct low byte must fail during inspection,
    // even when the claimed payload fits in the input and the datagram.
    std::array<std::byte, 270> oversized{};
    oversized[0] = std::byte{1};
    oversized[1] = std::byte{12};
    oversized[2] = std::byte{'S'};
    rejects([&] { replay::inspect(oversized, 1472); });
    auto bad = std::to_array(input);
    bad[2] = '?';
    rejects([&] { replay::inspect(std::as_bytes(std::span{bad}.first(14)), 48); });
    bad[2] = 'S';
    bad[14 + 7] = 0;
    rejects([&] { replay::inspect(std::as_bytes(std::span{bad}.first(28)), 48); });
    rejects([] { replay::Pacing{Mode::exchange_time, 1e-20}.deadline(1, 1); });
}
