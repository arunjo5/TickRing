#include "feed/handler.hpp"

#include <algorithm>
#include <array>
#include <bitset>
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

// All 15 contiguous ranges of five messages, plus an end marker. Enumerate
// four packets in any order, then close each session (possibly again).
void exhaustive_sessions() {
    constexpr unsigned records = 5;
    struct Range { unsigned first, last; };  // Inclusive, empty for end of session.
    std::array<Range, records * (records + 1) / 2 + 1> choices{};
    unsigned index = 0;
    for (unsigned i = 1; i <= records; ++i) {
        for (unsigned j = i; j <= records; ++j) choices[index++] = {i, j};
    }
    choices.back() = {records + 1, records};

    // Each hex digit of the trial number selects a packet, low digit first.
    static_assert(choices.size() == 16);
    for (unsigned trial = 0; trial < 65536; ++trial) {
        feed::Handler handler({}, records);
        std::bitset<records> seen;
        unsigned high = 0, gaps = 0, late = 0, duplicates = 0, ends = 0;
        for (unsigned step = 0; step <= 4; ++step) {
            const auto [first, last] = step == 4 ? choices.back() : choices[(trial >> (4 * step)) & 15];
            auto expect = [&](bool ok, std::source_location where = std::source_location::current()) {
                if (!ok) std::cerr << "trial " << trial << ", packet " << step + 1 << '\n';
                check(ok, where);
            };
            std::array<std::byte, 20 + records * 21> wire{};
            std::array<feed::Bytes, records> payloads{};
            const auto count = first > last ? 0xffffu : last - first + 1;
            mold::write_header(std::span{wire}.first<20>(), {{}, first, static_cast<std::uint16_t>(count)});
            std::size_t size = 20;
            if (first > last) ++ends;
            if (first > high + 1) ++gaps;
            for (auto seq = first; seq <= last; ++seq) {
                // The model counts every wire record separately, including
                // ones that heal old gaps without reaching the consumer.
                if (seen.test(seq - 1)) ++duplicates;
                else if (seq <= high) ++late;
                seen.set(seq - 1);

                // Alternate lengths to exercise overlap skips. A unique
                // timestamp identifies each record even with repeated types.
                const unsigned length = seq % 2 ? 12 : 19;
                wire[size + 1] = static_cast<std::byte>(length);
                auto body = std::span{wire}.subspan(size + 2, length);
                body[0] = static_cast<std::byte>(seq % 2 ? 'S' : 'D');
                body[10] = static_cast<std::byte>(seq);
                body.back() = seq % 2 ? std::byte{'O'} : static_cast<std::byte>(seq);
                payloads[seq - 1] = body;
                size += length + 2;
            }
            auto next = std::max(first, high + 1);
            handler.packet(std::span{wire}.first(size), [&](const auto& message, feed::Bytes payload,
                                                            std::uint64_t seq) {
                expect(seq == next && seq <= last);
                ++next;
                const auto expected = payloads[seq - 1];
                expect(payload.data() == expected.data() && payload.size() == expected.size());
                expect(message.header.timestamp_ns == seq && message.type == (seq % 2 ? 'S' : 'D'));
            });
            high = std::max(high, last);
            const auto& tracker = handler.sequence();
            expect(tracker.next() == high + 1 && tracker.missing() == high - seen.count());
            expect(tracker.gaps() == gaps && tracker.late() == late && tracker.duplicates() == duplicates);
            expect(handler.missing() == records - seen.count() && handler.messages == seen.count() - late);
            expect(handler.end_markers == ends && tracker.ended() == (ends != 0));
            expect(!handler.malformed && !tracker.errors());
            expect(handler.clean() == (ends && !gaps && !duplicates));
        }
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
    exhaustive_sessions();
}
