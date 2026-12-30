#pragma once

#include "plan.hpp"
#include "xdp/checksum.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>

namespace replay {

struct Wire {
    // Addresses are bytes in wire order. Ports are host-order numbers.
    std::array<std::byte, 6> source_mac, destination_mac;
    std::array<std::byte, 4> source_ip, destination_ip;
    std::uint16_t source_port, destination_port;
    mold::Session session;
};

class FrameBuilder {
    static constexpr std::size_t ip = 14, udp = ip + 20, payload = udp + 8;
    static constexpr std::size_t prefix = payload + mold::header_size;

    // Keep sums and their complements in native order throughout. Storing
    // the result with memcpy handles unaligned fields on either byte order.
    static std::uint16_t checksum(std::uint64_t sum) noexcept {
        sum = (sum >> 32) + (sum & 0xffffffffu);
        sum = (sum >> 16) + (sum & 0xffffu);
        sum = (sum >> 16) + (sum & 0xffffu);
        return static_cast<std::uint16_t>(~sum);
    }

    static void store(std::byte* p, std::uint16_t value) noexcept {
        std::memcpy(p, &value, sizeof(value));
    }

    std::array<std::byte, payload> header_{};
    mold::Session session_;
    std::uint64_t ip_seed_, udp_seed_;

public:
    explicit FrameBuilder(const Wire& wire) : session_(wire.session) {
        auto* p = header_.data();
        std::memcpy(p, wire.destination_mac.data(), 6);
        std::memcpy(p + 6, wire.source_mac.data(), 6);
        p[12] = std::byte{0x08};  // Ethernet II, IPv4
        p[ip] = std::byte{0x45};
        p[ip + 6] = std::byte{0x40};  // DF, identification stays zero
        p[ip + 8] = std::byte{64};
        p[ip + 9] = std::byte{17};
        std::memcpy(p + ip + 12, wire.source_ip.data(), 4);
        std::memcpy(p + ip + 16, wire.destination_ip.data(), 4);
        store(p + udp, mold::detail::swap_if_little(wire.source_port));
        store(p + udp + 2, mold::detail::swap_if_little(wire.destination_port));
        ip_seed_ = xdp::detail::sum_words(p + ip, 20);
        // Contiguous source and destination IPs followed by both UDP ports.
        udp_seed_ = xdp::detail::sum_words(p + ip + 12, 12) +
                    mold::detail::swap_if_little<std::uint16_t>(17);
    }

    // Packetizer already validated the ITCH blocks. They must not overlap out.
    // Ethernet padding is unnecessary even for the 62-byte control frames.
    [[nodiscard]] std::uint32_t write(std::span<std::byte> out, const Packet& packet) const {
        const auto n = packet.blocks.size();
        if (n > ip + 1500 - prefix || out.size() < prefix + n) {
            throw std::length_error("replay frame exceeds MTU or buffer");
        }
        if ((packet.count == 0 || packet.count == mold::end_of_session) != packet.blocks.empty()) {
            throw std::invalid_argument("invalid Mold data or control payload");
        }
        auto* p = out.data();
        std::memcpy(p, header_.data(), header_.size());
        const auto ip_len = mold::detail::swap_if_little(static_cast<std::uint16_t>(prefix + n - ip));
        const auto udp_len = mold::detail::swap_if_little(static_cast<std::uint16_t>(prefix + n - udp));
        store(p + ip + 2, ip_len);
        store(p + ip + 10, checksum(ip_seed_ + ip_len));
        store(p + udp + 4, udp_len);
        mold::write_header(out.subspan<payload, mold::header_size>(), {session_, packet.sequence, packet.count});
        if (n) std::memcpy(p + prefix, packet.blocks.data(), n);
        // UDP length occurs once in the pseudo-header and once in UDP.
        const auto code = checksum(udp_seed_ + 2u * udp_len +
                                   xdp::detail::sum_words(p + payload, mold::header_size + n));
        store(p + udp + 6, code ? code : 0xffff);  // Zero would disable IPv4 UDP checksums.
        return static_cast<std::uint32_t>(prefix + n);
    }
};

}  // namespace replay
