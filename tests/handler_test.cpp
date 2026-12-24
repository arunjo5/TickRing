#include "feed/handler.hpp"

#include <cstdlib>
#include <iostream>
#include <source_location>
#include <span>

namespace {

void check(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) {
        std::cerr << where.file_name() << ':' << where.line() << ": handler check failed\n";
        std::exit(EXIT_FAILURE);
    }
}

}  // namespace

int main() {
    char input[] =
        "TICKRING01\0\0\0\0\0\0\0\1\0\2"
        "\0\x0cS\0\0\0\0\0\0\0\0\0\1O"
        "\0\x13" "D\0\2\0\3\0\0\0\0\0\4\x01\x02\x03\x04\x05\x06\x07\x08";
    const auto packet = std::as_bytes(std::span{input, sizeof(input) - 1});
    feed::Handler handler({'T', 'I', 'C', 'K', 'R', 'I', 'N', 'G', '0', '1'}, 2);
    unsigned calls = 0;
    auto receive = [&]<class T>(const T& message, feed::Bytes payload, std::uint64_t sequence) {
        check(sequence == calls + 1);
        if constexpr (T::type == 'S') {
            check(calls == 0 && message.event_code == 'O');
            check(payload.data() == packet.data() + 22 && payload.size() == 12);
        } else if constexpr (T::type == 'D') {
            check(calls == 1 && message.order_reference == 0x0102030405060708ULL);
            check(payload.data() == packet.data() + 36 && payload.size() == 19);
        } else {
            check(false);
        }
        ++calls;
    };

    // Both final blocks are legal Mold framing but invalid ITCH. Neither
    // may publish the first System Event or consume its sequence number.
    input[36] = '?';
    handler.packet(packet, receive);
    input[35] = 0;
    handler.packet(packet.first(36), receive);
    check(handler.malformed == 2 && handler.sequence().next() == 1 && calls == 0);

    input[35] = 19;
    input[36] = 'D';
    input[0] = 'X';
    handler.packet(packet, receive);
    check(handler.sequence().errors() == 1 && calls == 0);
    input[0] = 'T';
    handler.packet(packet, receive);
    handler.packet(packet, receive);
    check(handler.sequence().duplicates() == 2 && handler.sequence().next() == 3);
    check(calls == 2 && handler.messages == 2 && handler.data_packets == 1);
}
