#include "receive/sinks.hpp"

#include <cstdlib>
#include <iostream>
#include <source_location>
#include <stdexcept>
#include <utility>

namespace {

void check(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) {
        std::cerr << "reference check failed at line " << where.line() << '\n';
        std::exit(EXIT_FAILURE);
    }
}

void reject(reference::Bytes bytes, std::uint64_t count) {
    try {
        (void)reference::prefix(bytes, count);
    } catch (const std::runtime_error&) {
        return;
    }
    check(false);
}

}  // namespace

int main() {
    // Equal-width fields with distinct values make swaps observable.
    char input[] =
        "\x00\x0cS\0\0\0\0\0\0\0\0\0\1O"
        "\x00\x23U\0\0\0\0\0\0\0\0\0\2"
        "\0\0\0\0\0\0\0\3\0\0\0\0\0\0\0\4"
        "\0\0\0\5\0\0\0\6";
    const auto file = std::as_bytes(std::span{input, sizeof(input) - 1});
    const auto first = file.subspan(2, 12);
    const auto second = file.subspan(16);
    const itch::SystemEvent event{{0, 0, 1}, 'O'};
    const itch::OrderReplace order{{0, 0, 2}, 3, 4, 5, 6};

    udp::Verify prefix(file, 1);
    prefix(event, first, 1);
    check(prefix.error().empty() && prefix.records() == 1 && prefix.matched() == 14);

    udp::Verify all(file, 2);
    all(event, first, 1);
    check(all.error() == "incomplete");
    all(order, second, 2);
    check(all.error().empty() && all.records() == 2 && all.matched() == file.size());

    // Simulate a decoder defect while the packet is byte-identical to the
    // reference. Neither a later record nor a retry may erase the failure.
    udp::Verify bad(file, 2);
    bad(event, first, 1);
    auto swapped = order;
    std::swap(swapped.original_reference, swapped.new_reference);
    bad(swapped, second, 2);
    bad(order, second, 2);
    check(bad.error() == "fields" && bad.records() == 1 && bad.matched() == 14);

    udp::Verify gap(file, 2);
    gap(order, second, 2);
    check(gap.error() == "sequence" && gap.records() == 0);
    udp::Verify length(file, 2);
    length(order, second, 1);
    check(length.error() == "length" && length.matched() == 0);

    reject(file.first(1), 1);
    reject(file.first(file.size() - 1), 2);
    reject(file, 3);
    input[26] = 0;  // Timestamp goes backwards.
    reject(file, 2);
    input[26] = 2;
    input[16] = '?';
    reject(file, 2);
    check(reference::prefix(file, 1).size() == 14);
}
