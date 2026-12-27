#include "feed/frame.h"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <source_location>
#include <vector>

namespace {

void check(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) {
        std::cerr << where.file_name() << ':' << where.line() << ": frame check failed\n";
        std::exit(EXIT_FAILURE);
    }
}

// The first byte is a sentinel to exercise unaligned reads. IPv4 DF is set.
// Destination 239.192.0.1:18000, four payload bytes followed by Ethernet padding.
using Frame = std::vector<unsigned char>;
const Frame plain{
    0xff,
    1, 0, 0x5e, 0x40, 0, 1, 2, 0, 0, 0, 0, 2, 8, 0,
    0x45, 0, 0, 32, 0, 1, 0x40, 0, 1, 17, 0, 0, 192, 0, 2, 1, 239, 192, 0, 1,
    0x9c, 0x40, 0x46, 0x50, 0, 12, 0, 0, 'D', 'A', 'T', 'A',
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};

bool parse(const Frame& frame, std::size_t length, feed_slice& slice) {
    feed_endpoint target{};
    std::memcpy(&target.address, "\xef\xc0\x00\x01", 4);
    std::memcpy(&target.port, "\x46\x50", 2);
    const auto* data = frame.data() + 1;
    return feed_datagram(data, data + length, &target, &slice) == 1;
}

void valid(const Frame& frame, unsigned offset, unsigned ip_offset) {
    feed_slice slice{};
    for (unsigned size = 0; size < offset + 4; ++size) check(!parse(frame, size, slice));
    check(parse(frame, offset + 4, slice));
    check(parse(frame, frame.size() - 1, slice));
    check(slice.offset == offset && slice.length == 4);
    check(slice.ip_offset == ip_offset);
    check(std::memcmp(frame.data() + 1 + slice.offset, "DATA", slice.length) == 0);
}

}  // namespace

int main() {
    valid(plain, 42, 14);
    auto tagged = plain;
    tagged.insert(tagged.begin() + 13, {0x81, 0, 0, 42});
    valid(tagged, 46, 18);
    tagged.insert(tagged.begin() + 13, {0x88, 0xa8, 0, 2});
    valid(tagged, 50, 22);
    tagged.insert(tagged.begin() + 13, {0x81, 0, 0, 1});
    feed_slice slice{};
    check(!parse(tagged, tagged.size() - 1, slice));

    auto options = plain;
    options[15] = 0x4f;
    options[18] = 72;
    options.insert(options.begin() + 35, 40, 1);  // Maximum IPv4 header, NOP options.
    valid(options, 82, 14);

    auto reject = [&](unsigned offset, unsigned char replacement) {
        auto frame = plain;
        frame[1 + offset] = replacement;
        check(!parse(frame, frame.size() - 1, slice));
    };
    reject(12, 0x86);   // Other EtherType.
    reject(14, 0x65);   // Other IP version.
    reject(14, 0x44);   // Short IHL.
    reject(14, 0x4f);   // Missing options.
    reject(17, 27);     // IP length too small for UDP.
    reject(16, 1);      // IP length beyond frame.
    reject(20, 0x20);   // More fragments.
    reject(21, 1);      // Nonzero fragment offset.
    reject(23, 6);      // TCP.
    reject(33, 2);      // Wrong destination address.
    reject(37, 0x51);   // Wrong destination port.
    reject(39, 7);      // Invalid UDP length.
    reject(39, 11);     // UDP shorter than IP payload.
    reject(39, 13);     // UDP longer than IP payload.
}
