#include "itch/decode.hpp"
#include "reference.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#include <source_location>
#include <span>
#include <string_view>
#include <type_traits>

namespace {

void check(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) {
        std::cerr << where.file_name() << ':' << where.line() << ": wire check failed\n";
        std::exit(EXIT_FAILURE);
    }
}

template <std::size_t N>
std::string_view text(const std::array<char, N>& field) {
    return {field.data(), field.size()};
}

// Handwritten ITCH 5.0 payloads, independent of the decoder's field offsets.
// Start one byte off alignment and preserve embedded NULs and trailing spaces.
template <std::size_t N, class Verify>
void test(char type, const char (&body)[N], Verify verify) {
    constexpr char header[] = "\x12\x34\xab\xcd\x45\x67\x89\xab\xcd\xef";
    alignas(8) char storage[1 + 11 + (N - 1)];
    auto wire = std::span{storage}.subspan(1);
    wire[0] = type;
    std::copy_n(header, 10, wire.begin() + 1);
    const bool global = type == 'S' || type == 'V' || type == 'W' || type == 'K';
    if (global) {
        wire[1] = wire[2] = 0;
    }
    std::copy_n(body, N - 1, wire.begin() + 11);

    const auto expected = reference::decode(std::as_bytes(wire));
    int calls = 0;
    const auto result = itch::decode(std::as_bytes(wire), [&](const auto& message) {
        ++calls;
        check(message.type == type);
        check(message.header.stock_locate == (global ? 0 : 0x1234));
        check(message.header.tracking_number == 0xabcd);
        check(message.header.timestamp_ns == 0x456789abcdefULL);
        if constexpr (std::is_invocable_v<Verify, decltype(message)>) {
            verify(message);
            const auto* other = std::get_if<std::remove_cvref_t<decltype(message)>>(&expected);
            check(other && *other == message);
            verify(*other);
        } else {
            check(false);
        }
    });
    check(result == itch::Error::none);
    check(calls == 1);
}

}  // namespace

int main() {
    test('S', "O", [](const itch::SystemEvent& m) {
        check(m.event_code == 'O');
    });
    test('R', "TEST    QN\x00\x00\x01\x23" "YSCBPNY2 \x00\x00\x00\x03" "N", [](const itch::StockDirectory& m) {
        check(text(m.stock) == "TEST    ");
        check(m.market_category == 'Q');
        check(m.financial_status == 'N');
        check(m.round_lot_size == 0x123);
        check(m.round_lots_only == 'Y');
        check(m.issue_classification == 'S');
        check(text(m.issue_subtype) == "CB");
        check(m.authenticity == 'P');
        check(m.short_sale_threshold == 'N');
        check(m.ipo_flag == 'Y');
        check(m.luld_tier == '2');
        check(m.etp_flag == ' ');
        check(m.etp_leverage_factor == 3);
        check(m.inverse_indicator == 'N');
    });
    test('H', "TEST    H T1  ", [](const itch::StockTradingAction& m) {
        check(text(m.stock) == "TEST    ");
        check(m.trading_state == 'H');
        check(m.reserved == ' ');
        check(text(m.reason) == "T1  ");
    });
    test('Y', "TEST    2", [](const itch::RegSho& m) {
        check(text(m.stock) == "TEST    ");
        check(m.action == '2');
    });
    test('L', "ABCDTEST    YPA", [](const itch::MarketParticipantPosition& m) {
        check(text(m.mpid) == "ABCD");
        check(text(m.stock) == "TEST    ");
        check(m.primary_market_maker == 'Y');
        check(m.market_maker_mode == 'P');
        check(m.participant_state == 'A');
    });
    test('V', "\x00\x00\x00\x91\x22\x33\x44\x55\x00\x00\x00\x83\x31\x42\x53\x64"
              "\x00\x00\x00\x75\x56\x67\x78\x89", [](const itch::MwcbDeclineLevel& m) {
        check(m.level_1 == 0x9122334455ULL);
        check(m.level_2 == 0x8331425364ULL);
        check(m.level_3 == 0x7556677889ULL);
    });
    test('W', "2", [](const itch::MwcbStatus& m) {
        check(m.breached_level == '2');
    });
    test('K', "TEST    \x00\x00\x85\x98" "A\x01\x23\x45\x67", [](const itch::IpoQuotingPeriod& m) {
        check(text(m.stock) == "TEST    ");
        check(m.release_time_seconds == 34200);
        check(m.release_qualifier == 'A');
        check(m.ipo_price == 0x01234567);
    });
    test('J', "TEST    \x10\x20\x30\x40\x11\x21\x31\x41\x09\x19\x29\x39\x00\x00\x00\x02",
         [](const itch::AuctionCollar& m) {
        check(text(m.stock) == "TEST    ");
        check(m.reference_price == 0x10203040);
        check(m.upper_price == 0x11213141);
        check(m.lower_price == 0x09192939);
        check(m.extension == 2);
    });
    test('h', "TEST    QH", [](const itch::OperationalHalt& m) {
        check(text(m.stock) == "TEST    ");
        check(m.market_code == 'Q');
        check(m.action == 'H');
    });
    test('A', "\x89\xab\xcd\xef\x01\x23\x45\x67" "B\x81\x23\x45\x67TEST    \x80\x02\x03\x04",
         [](const itch::AddOrder& m) {
        check(m.order_reference == 0x89abcdef01234567ULL);
        check(m.side == 'B');
        check(m.shares == 0x81234567U);
        check(text(m.stock) == "TEST    ");
        check(m.price == 0x80020304U);
    });
    test('F', "\x89\xab\xcd\xef\x01\x23\x45\x67S\x01\x23\x45\x67TEST    \x01\x02\x03\x04" "ABCD",
         [](const itch::AddOrderWithMpid& m) {
        check(m.order_reference == 0x89abcdef01234567ULL);
        check(m.side == 'S');
        check(m.shares == 0x01234567);
        check(text(m.stock) == "TEST    ");
        check(m.price == 0x01020304);
        check(text(m.attribution) == "ABCD");
    });
    test('E', "\x89\xab\xcd\xef\x01\x23\x45\x67\x01\x23\x45\x67\xfe\xdc\xba\x98\x76\x54\x32\x10",
         [](const itch::OrderExecuted& m) {
        check(m.order_reference == 0x89abcdef01234567ULL);
        check(m.executed_shares == 0x01234567);
        check(m.match_number == 0xfedcba9876543210ULL);
    });
    test('C', "\x89\xab\xcd\xef\x01\x23\x45\x67\x01\x23\x45\x67\xfe\xdc\xba\x98\x76\x54\x32\x10"
              "Y\x01\x02\x03\x04", [](const itch::OrderExecutedWithPrice& m) {
        check(m.order_reference == 0x89abcdef01234567ULL);
        check(m.executed_shares == 0x01234567);
        check(m.match_number == 0xfedcba9876543210ULL);
        check(m.printable == 'Y');
        check(m.execution_price == 0x01020304);
    });
    test('X', "\x89\xab\xcd\xef\x01\x23\x45\x67\x01\x23\x45\x67", [](const itch::OrderCancel& m) {
        check(m.order_reference == 0x89abcdef01234567ULL);
        check(m.cancelled_shares == 0x01234567);
    });
    test('D', "\x89\xab\xcd\xef\x01\x23\x45\x67", [](const itch::OrderDelete& m) {
        check(m.order_reference == 0x89abcdef01234567ULL);
    });
    test('U', "\x89\xab\xcd\xef\x01\x23\x45\x67\xfe\xdc\xba\x98\x76\x54\x32\x10"
              "\x01\x23\x45\x67\x01\x02\x03\x04", [](const itch::OrderReplace& m) {
        check(m.original_reference == 0x89abcdef01234567ULL);
        check(m.new_reference == 0xfedcba9876543210ULL);
        check(m.shares == 0x01234567);
        check(m.price == 0x01020304);
    });
    test('P', "\x00\x00\x00\x00\x00\x00\x00\x00" "B\x01\x23\x45\x67TEST    \x01\x02\x03\x04"
              "\xfe\xdc\xba\x98\x76\x54\x32\x10", [](const itch::Trade& m) {
        check(m.order_reference == 0);
        check(m.side == 'B');
        check(m.shares == 0x01234567);
        check(text(m.stock) == "TEST    ");
        check(m.price == 0x01020304);
        check(m.match_number == 0xfedcba9876543210ULL);
    });
    test('Q', "\x00\x00\x00\x01\x23\x45\x67\x89TEST    \x01\x02\x03\x04"
              "\xfe\xdc\xba\x98\x76\x54\x32\x10" "C", [](const itch::CrossTrade& m) {
        check(m.shares == 0x123456789ULL);
        check(text(m.stock) == "TEST    ");
        check(m.cross_price == 0x01020304);
        check(m.match_number == 0xfedcba9876543210ULL);
        check(m.cross_type == 'C');
    });
    test('B', "\xfe\xdc\xba\x98\x76\x54\x32\x10", [](const itch::BrokenTrade& m) {
        check(m.match_number == 0xfedcba9876543210ULL);
    });
    test('I', "\x00\x00\x00\x01\x23\x45\x67\x89\x00\x00\x00\x02\x34\x56\x78\x9a"
              "STEST    \x01\x02\x03\x04\x11\x12\x13\x14\x21\x22\x23\x24O2", [](const itch::OrderImbalance& m) {
        check(m.paired_shares == 0x123456789ULL);
        check(m.imbalance_shares == 0x23456789aULL);
        check(m.imbalance_direction == 'S');
        check(text(m.stock) == "TEST    ");
        check(m.far_price == 0x01020304);
        check(m.near_price == 0x11121314);
        check(m.current_reference_price == 0x21222324);
        check(m.cross_type == 'O');
        check(m.price_variation_indicator == '2');
    });
    test('N', "TEST    A", [](const itch::RetailPriceImprovement& m) {
        check(text(m.stock) == "TEST    ");
        check(m.interest_flag == 'A');
    });
    test('O', "TEST    Y\x01\x02\x03\x04\x21\x22\x23\x24\x11\x12\x13\x14"
              "\x00\x00\x45\x67\x89\xab\xcd\xef\x10\x20\x30\x40\x12\x34\x56\x78",
         [](const itch::DirectListing& m) {
        check(text(m.stock) == "TEST    ");
        check(m.open_eligibility == 'Y');
        check(m.minimum_price == 0x01020304);
        check(m.maximum_price == 0x21222324);
        check(m.near_execution_price == 0x11121314);
        check(m.near_execution_time == 0x456789abcdefULL);
        check(m.lower_collar == 0x10203040);
        check(m.upper_collar == 0x12345678);
    });
}
