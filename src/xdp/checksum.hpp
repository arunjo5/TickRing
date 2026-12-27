#pragma once

#include "feed/frame.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace xdp {
namespace detail {

// One's-complement addition is independent of word order. Using native
// order throughout leaves the all-ones validation result unchanged.
inline std::uint64_t sum_words(const std::byte* p, std::size_t size) noexcept {
    // Even the largest IPv4 packet fits in a 64-bit accumulator. Defer
    // all end-around carries until the end so this loop can vectorize.
    std::uint64_t sum = 0;
    while (size >= 4) {
        std::uint32_t word;
        std::memcpy(&word, p, 4);
        sum += word;
        p += 4;
        size -= 4;
    }
    if (size >= 2) {
        std::uint16_t pair;
        std::memcpy(&pair, p, 2);
        sum += pair;
        p += 2;
        size -= 2;
    }
    if (size) {
        std::uint16_t padded = 0;
        std::memcpy(&padded, p, 1);
        sum += padded;
    }
    return sum;
}

inline bool all_ones(std::uint64_t sum) noexcept {
    sum = (sum >> 32) + (sum & 0xffffffffu);
    sum = (sum >> 16) + (sum & 0xffffu);
    sum = (sum >> 16) + (sum & 0xffffu);
    return sum == 0xffff;
}

}  // namespace detail

// Precondition: feed_datagram validated the frame and returned this slice.
// AF_XDP bypasses the IP and UDP checksum handling in the socket path.
[[nodiscard]] inline bool valid_checksums(std::span<const std::byte> frame,
                                          const feed_slice& slice) noexcept {
    const auto* ip = frame.data() + slice.ip_offset;
    const auto* udp = frame.data() + slice.offset - 8;
    const auto ihl = static_cast<std::size_t>(udp - ip);
    // Both checks cover the addresses. The common no-options header
    // reduces to two fixed-size sums, with no variable-length loop.
    const auto addresses = detail::sum_words(ip + 12, 8);
    auto header = detail::sum_words(ip, 12) + addresses;
    if (ihl > 20) header += detail::sum_words(ip + 20, ihl - 20);
    if (!detail::all_ones(header)) return false;
    if (udp[6] == std::byte{} && udp[7] == std::byte{}) return true;  // Optional for IPv4.

    // Pseudo-header: source and destination, zero + protocol, UDP length.
    constexpr auto protocol = std::endian::native == std::endian::little ? 17u << 8 : 17u;
    std::uint16_t length;
    std::memcpy(&length, udp + 4, 2);
    const auto pseudo = addresses + protocol + length;
    return detail::all_ones(pseudo + detail::sum_words(udp, slice.length + 8));
}

}  // namespace xdp
