#include "replay/frame.hpp"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <source_location>

namespace {

void check(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) {
        std::cerr << where.file_name() << ':' << where.line() << ": TX frame check failed\n";
        std::exit(EXIT_FAILURE);
    }
}

using Byte = std::byte;
constexpr replay::Wire wire{
    {Byte{2}, Byte{0}, Byte{1}, Byte{2}, Byte{3}, Byte{4}},
    {Byte{2}, Byte{5}, Byte{6}, Byte{7}, Byte{8}, Byte{9}},
    {Byte{192}, Byte{0}, Byte{2}, Byte{1}}, {Byte{192}, Byte{0}, Byte{2}, Byte{2}},
    18001, 18000, {'T', 'I', 'C', 'K', 'R', 'I', 'N', 'G', '0', '1'}};
constexpr std::uint64_t sequence = 0x0102030405060708ULL;

// Reference sums read network bytes one by one, padding only the last word.
unsigned sum(const unsigned char* p, unsigned bytes, unsigned s = 0) {
    for (unsigned i = 0; i < bytes; ++i) s += static_cast<unsigned>(p[i]) << (i % 2 ? 0 : 8);
    while (s >> 16) s = (s >> 16) + (s & 0xffff);
    return s;
}

unsigned verify(const replay::FrameBuilder& builder, replay::Bytes blocks, std::uint16_t count) {
    std::array<Byte, 1516> buffer;
    buffer.fill(Byte{0xa5});
    const auto n = static_cast<unsigned>(62 + blocks.size());
    auto out = std::span(buffer).subspan(1, n);
    check(builder.write(out, {blocks, sequence, count, 0}) == n);
    check(buffer.front() == Byte{0xa5} && buffer[n + 1] == Byte{0xa5});
    const auto* p = reinterpret_cast<const unsigned char*>(out.data());
    constexpr unsigned char ethernet[]{2,5,6,7,8,9, 2,0,1,2,3,4, 8,0};
    constexpr unsigned char ips_ports[]{192,0,2,1, 192,0,2,2, 0x46,0x51, 0x46,0x50};
    check(std::memcmp(p, ethernet, 14) == 0 && std::memcmp(p + 26, ips_ports, 12) == 0);
    check(p[14] == 0x45 && p[15] == 0 && feed_be16(p + 16) == n - 14);
    check(feed_be16(p + 18) == 0 && feed_be16(p + 20) == 0x4000 && p[22] == 64 && p[23] == 17);
    check(sum(p + 14, 20) == 0xffff);
    const auto length = n - 34;
    check(feed_be16(p + 38) == length && feed_be16(p + 40) != 0);
    check(sum(p + 34, length, sum(p + 26, 8, 17 + length)) == 0xffff);
    check(std::memcmp(p + 42, "TICKRING01\x01\x02\x03\x04\x05\x06\x07\x08", 18) == 0);
    check(feed_be16(p + 60) == count);
    check(std::equal(blocks.begin(), blocks.end(), out.begin() + 62));

    feed_endpoint target{};
    std::memcpy(&target.address, wire.destination_ip.data(), 4);
    std::memcpy(&target.port, "\x46\x50", 2);
    feed_slice slice{};
    check(feed_datagram(p, p + n, &target, &slice));
    check(xdp::valid_checksums(out, slice));
    auto header = mold::parse(out.subspan(slice.offset, slice.length));
    check(header && header->sequence == sequence && header->session == wire.session && header->count == count);
    return feed_be16(p + 40);
}

}  // namespace

int main() {
    const replay::FrameBuilder builder(wire);
    verify(builder, {}, 0);
    verify(builder, {}, mold::end_of_session);
    std::array<Byte, 1453> data{};
    for (std::size_t i = 2; i < data.size(); ++i) data[i] = static_cast<Byte>(i * 37u);
    for (unsigned n = 2; n <= 1452; ++n) {
        data[0] = static_cast<Byte>((n - 2) >> 8);
        data[1] = static_cast<Byte>(n - 2);
        verify(builder, std::span(data).first(n), 1);
    }
    // Stress end-around carry across hundreds of maximum 32-bit words.
    std::fill(data.begin() + 2, data.end(), Byte{0xff});
    verify(builder, std::span(data).first(1452), 1);

    const Byte two[]{Byte{0}, Byte{1}, Byte{2}, Byte{0}, Byte{0}};
    verify(builder, two, 2);

    // Putting the original checksum in a zero payload word makes the
    // complemented checksum zero. Its required on-wire encoding is 0xffff.
    Byte cancel[]{Byte{0}, Byte{2}, Byte{0}, Byte{0}};
    const auto code = verify(builder, cancel, 1);
    check(code != 0xffff);
    cancel[2] = static_cast<Byte>(code >> 8);
    cancel[3] = static_cast<Byte>(code);
    check(verify(builder, cancel, 1) == 0xffff);

    std::array<Byte, 2048> output{};
    auto reject = [&](unsigned size, replay::Bytes blocks, std::uint16_t count) {
        try {
            (void)builder.write(std::span(output).first(size), {blocks, sequence, count, 0});
            check(false);
        } catch (const std::logic_error&) {}
        check(output == std::array<Byte, 2048>{});
    };
    reject(61, {}, 0);
    reject(65, cancel, 1);
    reject(2048, data, 1);
    reject(2048, cancel, mold::end_of_session);
    reject(2048, {}, 1);
}
