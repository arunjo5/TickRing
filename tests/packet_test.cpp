#include "mold/packet.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#include <source_location>
#include <span>
#include <string_view>

namespace {

using namespace std::string_view_literals;

void check(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) {
        std::cerr << where.file_name() << ':' << where.line() << ": packet check failed\n";
        std::exit(EXIT_FAILURE);
    }
}

auto bytes(std::string_view text) {
    return std::as_bytes(std::span{text.data(), text.size()});
}

void data_packet() {
    // Unaligned input, space-padded session, a zero-length middle block,
    // and an embedded zero in the last payload.
    alignas(8) constexpr char input[] =
        "_TICKRING  \x81\x23\x45\x67\x89\xab\xcd\xef\x00\x03"
        "\x00\x01X\x00\x00\x00\x03" "A\x00Z";
    const auto packet = bytes({input + 1, sizeof(input) - 2});
    const auto header = mold::parse(packet);
    check(header.has_value());
    check(std::string_view(header->session.data(), 10) == "TICKRING  ");
    check(header->sequence == 0x8123456789abcdefULL);
    check(header->count == 3);

    alignas(8) std::array<std::byte, 22> output{};
    output.fill(std::byte{0xaa});
    mold::write_header(std::span{output}.subspan<1, 20>(), *header);
    check(std::equal(output.begin() + 1, output.end() - 1, packet.begin()));
    check(output.front() == std::byte{0xaa} && output.back() == std::byte{0xaa});

    constexpr std::array expected{"X"sv, ""sv, "A\x00Z"sv};
    std::size_t index = 0;
    mold::for_each_message(packet, [&](std::span<const std::byte> message) {
        check(index < expected.size());
        const auto wanted = bytes(expected[index++]);
        check(std::equal(message.begin(), message.end(), wanted.begin(), wanted.end()));
    });
    check(index == expected.size());
    for (std::size_t size = 0; size < packet.size(); ++size) {
        check(!mold::parse(packet.first(size)));
    }
}

void controls() {
    for (auto count : {std::uint16_t{0}, mold::end_of_session}) {
        const auto packet = bytes(count == 0
            ? "1234567890\xff\xff\xff\xff\xff\xff\xff\xff\x00\x00"sv
            : "1234567890\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff"sv);
        const auto header = mold::parse(packet);
        check(header && header->count == count && header->sequence == UINT64_MAX);
        mold::for_each_message(packet, [](auto) { check(false); });
        std::array<std::byte, 22> output{};
        mold::write_header(std::span{output}.first<20>(), *header);
        check(std::equal(packet.begin(), packet.end(), output.begin()));
        check(!mold::parse(output));
    }
}

}  // namespace

int main() {
    data_packet();
    controls();

    // Extra byte, undeclared block, overstated length, and next-sequence overflow.
    check(!mold::parse(bytes("1234567890abcdefgh\x00\x01\x00\x00!"sv)));
    check(!mold::parse(bytes("1234567890abcdefgh\x00\x01\x00\x00\x00\x00"sv)));
    check(!mold::parse(bytes("1234567890abcdefgh\x00\x01\xff\xff"sv)));
    check(!mold::parse(bytes("1234567890\xff\xff\xff\xff\xff\xff\xff\xfe"
                             "\x00\x02\x00\x00\x00\x00"sv)));
    check(mold::parse(bytes("1234567890\xff\xff\xff\xff\xff\xff\xff\xfd"
                            "\x00\x02\x00\x00\x00\x00"sv)).has_value());

    // Both the length and count fields must use all 16 bits.
    std::array<std::byte, 20 + 2 + 256> long_block{};
    long_block[19] = std::byte{1};
    long_block[20] = std::byte{1};
    check(mold::parse(long_block).has_value());
    mold::for_each_message(long_block, [](auto payload) { check(payload.size() == 256); });
    std::array<std::byte, 20 + 256 * 2> many_blocks{};
    many_blocks[18] = std::byte{1};
    const auto header = mold::parse(many_blocks);
    check(header && header->count == 256);
}
