#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <type_traits>

namespace mold {

using Session = std::array<char, 10>;
inline constexpr std::size_t header_size = 20;
inline constexpr std::uint16_t end_of_session = 0xffff;

struct Header {
    Session session;
    std::uint64_t sequence;  // First message, or the next expected one for control packets.
    std::uint16_t count;
};

namespace detail {

// Converting between host and big-endian order is symmetric. The sequence
// starts at byte 10, so use memcpy for potentially unaligned loads and stores.
template <class T>
T swap_if_little(T value) noexcept {
    static_assert(std::endian::native == std::endian::little ||
                  std::endian::native == std::endian::big);
    static_assert(std::is_same_v<T, std::uint16_t> || std::is_same_v<T, std::uint64_t>);
    if constexpr (std::endian::native == std::endian::big) return value;
    if constexpr (sizeof(T) == 2) return __builtin_bswap16(value);
    else return __builtin_bswap64(value);
}

template <class T>
T load(const std::byte* p) noexcept {
    T value;
    std::memcpy(&value, p, sizeof(value));
    return swap_if_little(value);
}

}  // namespace detail

inline void write_header(std::span<std::byte, header_size> out, const Header& header) noexcept {
    const auto sequence = detail::swap_if_little(header.sequence);
    const auto count = detail::swap_if_little(header.count);
    std::memcpy(out.data(), header.session.data(), header.session.size());
    std::memcpy(out.data() + 10, &sequence, sizeof(sequence));
    std::memcpy(out.data() + 18, &count, sizeof(count));
}

// Validate the whole datagram before it can advance a sequence tracker or
// deliver a partial packet. A zero-length block is legal at the Mold layer.
[[nodiscard]] inline std::optional<Header> parse_checked(std::span<const std::byte> packet,
                                                         auto&& valid_message) noexcept {
    if (packet.size() < header_size) return std::nullopt;
    Header header;
    std::memcpy(header.session.data(), packet.data(), header.session.size());
    header.sequence = detail::load<std::uint64_t>(packet.data() + 10);
    header.count = detail::load<std::uint16_t>(packet.data() + 18);
    auto body = packet.subspan(header_size);
    if (header.count == 0 || header.count == end_of_session) {
        if (!body.empty()) return std::nullopt;
        return header;
    }
    if (header.sequence > std::numeric_limits<std::uint64_t>::max() - header.count) {
        return std::nullopt;
    }
    for (unsigned i = 0; i < header.count; ++i) {
        if (body.size() < 2) return std::nullopt;
        const std::size_t size = detail::load<std::uint16_t>(body.data());
        if (size > body.size() - 2 || !valid_message(body.subspan(2, size))) return std::nullopt;
        body = body.subspan(2 + size);
    }
    if (!body.empty()) return std::nullopt;
    return header;
}

[[nodiscard]] inline std::optional<Header> parse(std::span<const std::byte> packet) noexcept {
    return parse_checked(packet, [](auto) { return true; });
}

// Precondition: parse(packet) succeeded, the datagram remains unchanged
// and skip does not exceed the number of message blocks.
// Payload spans borrow the packet storage, including for empty messages.
inline void for_each_message(std::span<const std::byte> packet, auto&& receive, std::size_t skip = 0) {
    auto body = packet.subspan(header_size);
    for (std::size_t i = 0; i < skip; ++i) {
        body = body.subspan(2 + detail::load<std::uint16_t>(body.data()));
    }
    while (!body.empty()) {
        const std::size_t size = detail::load<std::uint16_t>(body.data());
        receive(body.subspan(2, size));
        body = body.subspan(2 + size);
    }
}

}  // namespace mold
