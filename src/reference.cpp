#include "reference.hpp"

#include <stdexcept>
#include <string>

namespace reference {
namespace {

// Offsets include the message type and exclude the file length. Read integers
// one byte at a time, including the six-byte ITCH 5.0 timestamp.
struct Record {
    Bytes data;

    char alpha(std::size_t offset) const {
        return std::to_integer<char>(data[offset]);
    }

    template<std::size_t N>
    std::array<char, N> text(std::size_t offset) const {
        std::array<char, N> out;
        for (std::size_t i = 0; i < N; ++i) out[i] = alpha(offset + i);
        return out;
    }

    std::uint64_t number(std::size_t offset, unsigned width) const {
        std::uint64_t value = 0;
        for (unsigned i = 0; i < width; ++i) {
            value = value * 256 + std::to_integer<unsigned>(data[offset + i]);
        }
        return value;
    }

    std::uint16_t u16(std::size_t offset) const { return static_cast<std::uint16_t>(number(offset, 2)); }
    std::uint32_t u32(std::size_t offset) const { return static_cast<std::uint32_t>(number(offset, 4)); }
    std::uint64_t u64(std::size_t offset) const { return number(offset, 8); }
};

// Literal Nasdaq sizes, independent of the production layout and C++ field widths.
bool valid(Record r) {
    if (r.data.empty()) return false;
    const auto n = r.data.size();
    switch (r.alpha(0)) {
    case 'S': case 'W': return n == 12;
    case 'D': case 'B': return n == 19;
    case 'Y': case 'N': return n == 20;
    case 'h': return n == 21;
    case 'X': return n == 23;
    case 'H': return n == 25;
    case 'L': return n == 26;
    case 'K': return n == 28;
    case 'E': return n == 31;
    case 'V': case 'J': case 'U': return n == 35;
    case 'A': case 'C': return n == 36;
    case 'R': return n == 39;
    case 'F': case 'Q': return n == 40;
    case 'P': return n == 44;
    case 'O': return n == 48;
    case 'I': return n == 50;
    default: return false;
    }
}

}  // namespace

Bytes prefix(Bytes file, std::uint64_t count) {
    std::size_t offset = 0;
    std::uint64_t previous = 0;
    for (std::uint64_t i = 0; i < count; ++i) {
        const auto fail = [&](const char* why) {
            throw std::runtime_error("reference record " + std::to_string(i + 1) +
                                     ", byte " + std::to_string(offset) + ": " + why);
        };
        const auto rest = file.subspan(offset);
        if (rest.size() < 2) fail("missing length");
        const auto size = Record{rest}.u16(0);
        if (size > rest.size() - 2) fail("truncated record");
        const Record r{rest.subspan(2, size)};
        if (!valid(r)) fail("invalid ITCH type or size");
        const auto timestamp = r.number(5, 6);
        if (timestamp < previous) fail("timestamps out of order");
        previous = timestamp;
        offset += 2u + size;
    }
    return file.first(offset);
}

Message decode(Bytes payload) noexcept {
    const Record r{payload};
    if (!valid(r)) return {};
    const itch::Header h{.stock_locate = r.u16(1), .tracking_number = r.u16(3),
                         .timestamp_ns = r.number(5, 6)};
    switch (r.alpha(0)) {
    case 'S':
        return itch::SystemEvent{.header = h, .event_code = r.alpha(11)};
    case 'R':
        return itch::StockDirectory{
            .header = h, .stock = r.text<8>(11), .market_category = r.alpha(19),
            .financial_status = r.alpha(20), .round_lot_size = r.u32(21),
            .round_lots_only = r.alpha(25), .issue_classification = r.alpha(26),
            .issue_subtype = r.text<2>(27), .authenticity = r.alpha(29),
            .short_sale_threshold = r.alpha(30), .ipo_flag = r.alpha(31),
            .luld_tier = r.alpha(32), .etp_flag = r.alpha(33),
            .etp_leverage_factor = r.u32(34), .inverse_indicator = r.alpha(38)};
    case 'H':
        return itch::StockTradingAction{.header = h, .stock = r.text<8>(11),
            .trading_state = r.alpha(19), .reserved = r.alpha(20), .reason = r.text<4>(21)};
    case 'Y':
        return itch::RegSho{.header = h, .stock = r.text<8>(11), .action = r.alpha(19)};
    case 'L':
        return itch::MarketParticipantPosition{.header = h, .mpid = r.text<4>(11),
            .stock = r.text<8>(15), .primary_market_maker = r.alpha(23),
            .market_maker_mode = r.alpha(24), .participant_state = r.alpha(25)};
    case 'V':
        return itch::MwcbDeclineLevel{.header = h, .level_1 = r.u64(11),
            .level_2 = r.u64(19), .level_3 = r.u64(27)};
    case 'W':
        return itch::MwcbStatus{.header = h, .breached_level = r.alpha(11)};
    case 'K':
        return itch::IpoQuotingPeriod{.header = h, .stock = r.text<8>(11),
            .release_time_seconds = r.u32(19), .release_qualifier = r.alpha(23), .ipo_price = r.u32(24)};
    case 'J':
        return itch::AuctionCollar{.header = h, .stock = r.text<8>(11), .reference_price = r.u32(19),
            .upper_price = r.u32(23), .lower_price = r.u32(27), .extension = r.u32(31)};
    case 'h':
        return itch::OperationalHalt{.header = h, .stock = r.text<8>(11),
            .market_code = r.alpha(19), .action = r.alpha(20)};
    case 'A':
        return itch::AddOrder{.header = h, .order_reference = r.u64(11), .side = r.alpha(19),
            .shares = r.u32(20), .stock = r.text<8>(24), .price = r.u32(32)};
    case 'F':
        return itch::AddOrderWithMpid{.header = h, .order_reference = r.u64(11), .side = r.alpha(19),
            .shares = r.u32(20), .stock = r.text<8>(24), .price = r.u32(32), .attribution = r.text<4>(36)};
    case 'E':
        return itch::OrderExecuted{.header = h, .order_reference = r.u64(11),
            .executed_shares = r.u32(19), .match_number = r.u64(23)};
    case 'C':
        return itch::OrderExecutedWithPrice{.header = h, .order_reference = r.u64(11),
            .executed_shares = r.u32(19), .match_number = r.u64(23),
            .printable = r.alpha(31), .execution_price = r.u32(32)};
    case 'X':
        return itch::OrderCancel{.header = h, .order_reference = r.u64(11), .cancelled_shares = r.u32(19)};
    case 'D':
        return itch::OrderDelete{.header = h, .order_reference = r.u64(11)};
    case 'U':
        return itch::OrderReplace{.header = h, .original_reference = r.u64(11),
            .new_reference = r.u64(19), .shares = r.u32(27), .price = r.u32(31)};
    case 'P':
        return itch::Trade{.header = h, .order_reference = r.u64(11), .side = r.alpha(19),
            .shares = r.u32(20), .stock = r.text<8>(24), .price = r.u32(32), .match_number = r.u64(36)};
    case 'Q':
        return itch::CrossTrade{.header = h, .shares = r.u64(11), .stock = r.text<8>(19),
            .cross_price = r.u32(27), .match_number = r.u64(31), .cross_type = r.alpha(39)};
    case 'B':
        return itch::BrokenTrade{.header = h, .match_number = r.u64(11)};
    case 'I':
        return itch::OrderImbalance{.header = h, .paired_shares = r.u64(11),
            .imbalance_shares = r.u64(19), .imbalance_direction = r.alpha(27),
            .stock = r.text<8>(28), .far_price = r.u32(36), .near_price = r.u32(40),
            .current_reference_price = r.u32(44), .cross_type = r.alpha(48),
            .price_variation_indicator = r.alpha(49)};
    case 'N':
        return itch::RetailPriceImprovement{.header = h, .stock = r.text<8>(11), .interest_flag = r.alpha(19)};
    case 'O':
        return itch::DirectListing{.header = h, .stock = r.text<8>(11), .open_eligibility = r.alpha(19),
            .minimum_price = r.u32(20), .maximum_price = r.u32(24), .near_execution_price = r.u32(28),
            .near_execution_time = r.u64(32), .lower_collar = r.u32(40), .upper_collar = r.u32(44)};
    default: return {};
    }
}

}  // namespace reference
