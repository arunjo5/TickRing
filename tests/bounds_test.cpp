#include "itch/decode.hpp"
#include "reference.hpp"
#include "round_trip.hpp"

#include <array>
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <span>

namespace {

// Table of exact Nasdaq wire lengths, calculated independently of sizeof.
constexpr std::array<unsigned, 256> sizes = [] {
    std::array<unsigned, 256> s{};
    s['S'] = 12; s['R'] = 39; s['H'] = 25; s['Y'] = 20; s['L'] = 26;
    s['V'] = 35; s['W'] = 12; s['K'] = 28; s['J'] = 35; s['h'] = 21;
    s['A'] = 36; s['F'] = 40; s['E'] = 31; s['C'] = 36; s['X'] = 23;
    s['D'] = 19; s['U'] = 35; s['P'] = 44; s['Q'] = 40; s['B'] = 19;
    s['I'] = 50; s['N'] = 20; s['O'] = 48;
    return s;
}();

bool same_decode(std::span<const std::byte> payload, const reference::Message& original) {
    const auto changed = reference::decode(payload);
    if (changed == original) return false;
    unsigned calls = 0;
    bool matches = false;
    const auto status = itch::decode(payload, [&](auto message) {
        ++calls;
        const auto* expected = std::get_if<decltype(message)>(&changed);
        matches = expected && *expected == message;
    });
    return status == itch::Error::none && calls == 1 && matches;
}

void check(unsigned type, std::span<std::byte> payload) {
    using itch::Error;
    Error expected = Error::none;
    if (payload.empty()) {
        expected = Error::empty_message;
    } else {
        payload.front() = static_cast<std::byte>(type);
        if (sizes[type] == 0) expected = Error::unknown_type;
        else if (sizes[type] != payload.size()) expected = Error::wrong_length;
    }

    int calls = 0;
    const auto other = reference::decode(payload);
    bool matches = std::holds_alternative<std::monostate>(other) == (expected != Error::none);
    const auto result = itch::decode(payload, [&](auto message) {
        ++calls;
        const auto* decoded = std::get_if<decltype(message)>(&other);
        matches &= decoded && *decoded == message && audit::matches_wire(message, payload);
        // Each non-type byte must change a decoded value, and the two
        // decoders must still agree after every individual bit flip.
        for (auto& byte : payload.subspan(1)) {
            for (unsigned bit = 0; bit < 8; ++bit) {
                const auto mask = static_cast<std::byte>(1u << bit);
                byte ^= mask;
                matches &= same_decode(payload, other);
                byte ^= mask;
            }
        }
        // A verifier that silently discards high timestamp bits would pass
        // an exact round trip even if the decoder set bits outside the field.
        message.header.timestamp_ns |= 1ULL << 48;
        matches &= !audit::matches_wire(message, payload);
        message.header.timestamp_ns &= (1ULL << 48) - 1;
        payload.back() ^= std::byte{1};
        matches &= !audit::matches_wire(message, payload);
    });
    if (result != expected || calls != (expected == Error::none ? 1 : 0) || !matches) {
        std::cerr << "failed type byte " << type << ", length " << payload.size() << '\n';
        std::exit(EXIT_FAILURE);
    }
}

}  // namespace

int main() {
    // Place every payload at the end of the allocation to expose overreads to ASan.
    std::array<std::byte, 65535> storage;
    for (std::size_t i = 0; i < storage.size(); ++i) storage[i] = static_cast<std::byte>(i);
    auto bytes = std::span{storage};
    check(0, bytes.last(0));
    for (unsigned type = 0; type < sizes.size(); ++type) {
        if (itch::wire_size(static_cast<std::byte>(type)) != sizes[type]) {
            std::cerr << "unexpected replay length for type " << type << '\n';
            return EXIT_FAILURE;
        }
        for (std::size_t length = 1; length <= 51; ++length) {
            check(type, bytes.last(length));
        }
        check(type, bytes);
    }
}
