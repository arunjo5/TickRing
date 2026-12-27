#include "xdp/checksum.hpp"

#include <cstdlib>
#include <iostream>
#include <source_location>
#include <vector>

namespace {

void check(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) {
        std::cerr << where.file_name() << ':' << where.line() << ": checksum check failed\n";
        std::exit(EXIT_FAILURE);
    }
}

void put(unsigned char* p, unsigned value) {
    p[0] = static_cast<unsigned char>(value >> 8);
    p[1] = static_cast<unsigned char>(value);
}

// Independent big-endian reference, folding after every 16-bit addition.
unsigned checksum(const unsigned char* p, unsigned size, unsigned sum = 0) {
    for (unsigned i = 0; i < size; i += 2) {
        sum += static_cast<unsigned>(p[i]) << 8;
        if (i + 1 < size) sum += p[i + 1];
        sum = (sum >> 16) + (sum & 0xffff);
    }
    return sum ^ 0xffff;
}

void exercise(unsigned size, unsigned ihl) {
    // Unaligned IP header, with a nonzero padding byte after the payload.
    std::vector<unsigned char> storage(1 + 14 + ihl + 8 + size + 1);
    storage.back() = 0xaa;
    auto* frame = storage.data() + 1;
    put(frame + 12, 0x0800);
    auto* ip = frame + 14;
    ip[0] = static_cast<unsigned char>(0x40 + ihl / 4);
    put(ip + 2, ihl + 8 + size);
    ip[8] = 64;
    ip[9] = 17;
    ip[12] = 192;
    ip[15] = 1;
    ip[16] = 239;
    ip[19] = 2;
    for (unsigned i = 20; i < ihl; ++i) ip[i] = 1;
    put(ip + 10, checksum(ip, ihl));

    auto* udp = ip + ihl;
    put(udp, 1234);
    put(udp + 2, 18000);
    put(udp + 4, 8 + size);
    for (unsigned i = 0; i < size; ++i) udp[8 + i] = static_cast<unsigned char>(i * 37 + size);
    const auto pseudo = checksum(ip + 12, 8, 17 + 8 + size) ^ 0xffff;
    const auto code = checksum(udp, size + 8, pseudo);
    put(udp + 6, code ? code : 0xffff);

    feed_endpoint target{};
    std::memcpy(&target.address, ip + 16, 4);
    std::memcpy(&target.port, udp + 2, 2);
    feed_slice slice{};
    check(feed_datagram(frame, storage.data() + storage.size(), &target, &slice));
    const auto bytes = std::as_bytes(std::span{frame, storage.size() - 1});
    check(xdp::valid_checksums(bytes, slice));
    udp[size ? 7 + size : 0] ^= 1;
    check(!xdp::valid_checksums(bytes, slice));
    udp[size ? 7 + size : 0] ^= 1;

    // Change the source, repair just the IP checksum and verify that UDP
    // still rejects the modified pseudo-header.
    ip[15] ^= 1;
    put(ip + 10, 0);
    put(ip + 10, checksum(ip, ihl));
    check(!xdp::valid_checksums(bytes, slice));
    put(udp + 6, 0);
    check(xdp::valid_checksums(bytes, slice));
    ip[ihl == 20 ? 8 : ihl - 1] ^= 1;
    check(!xdp::valid_checksums(bytes, slice));
}

}  // namespace

int main() {
    for (unsigned size = 0; size <= 1472; ++size) exercise(size, 20);
    exercise(47, 24);
    exercise(65535 - 60 - 8, 60);
}
