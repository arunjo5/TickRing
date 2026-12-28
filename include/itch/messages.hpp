#pragma once

#include <array>
#include <cstdint>

namespace itch {

// Host-side values, never overlaid on wire bytes. Alpha fields retain space padding.
using Stock = std::array<char, 8>;
using Mpid = std::array<char, 4>;
using Price4 = std::uint32_t;  // Units of 10^-4.
using Price8 = std::uint64_t;  // Units of 10^-8.

struct Header {
    std::uint16_t stock_locate;
    std::uint16_t tracking_number;
    std::uint64_t timestamp_ns;  // 48 bits on the wire, since midnight.

    bool operator==(const Header&) const = default;
};

struct SystemEvent {
    static constexpr char type = 'S';
    Header header;
    char event_code;

    bool operator==(const SystemEvent&) const = default;
};

struct StockDirectory {
    static constexpr char type = 'R';
    Header header;
    Stock stock;
    char market_category;
    char financial_status;
    std::uint32_t round_lot_size;
    char round_lots_only;
    char issue_classification;
    std::array<char, 2> issue_subtype;
    char authenticity;
    char short_sale_threshold;
    char ipo_flag;
    char luld_tier;
    char etp_flag;
    std::uint32_t etp_leverage_factor;
    char inverse_indicator;

    bool operator==(const StockDirectory&) const = default;
};

struct StockTradingAction {
    static constexpr char type = 'H';
    Header header;
    Stock stock;
    char trading_state;
    char reserved;
    std::array<char, 4> reason;

    bool operator==(const StockTradingAction&) const = default;
};

struct RegSho {
    static constexpr char type = 'Y';
    Header header;
    Stock stock;
    char action;

    bool operator==(const RegSho&) const = default;
};

struct MarketParticipantPosition {
    static constexpr char type = 'L';
    Header header;
    Mpid mpid;
    Stock stock;
    char primary_market_maker;
    char market_maker_mode;
    char participant_state;

    bool operator==(const MarketParticipantPosition&) const = default;
};

struct MwcbDeclineLevel {
    static constexpr char type = 'V';
    Header header;
    Price8 level_1;
    Price8 level_2;
    Price8 level_3;

    bool operator==(const MwcbDeclineLevel&) const = default;
};

struct MwcbStatus {
    static constexpr char type = 'W';
    Header header;
    char breached_level;

    bool operator==(const MwcbStatus&) const = default;
};

struct IpoQuotingPeriod {
    static constexpr char type = 'K';
    Header header;
    Stock stock;
    std::uint32_t release_time_seconds;
    char release_qualifier;
    Price4 ipo_price;

    bool operator==(const IpoQuotingPeriod&) const = default;
};

struct AuctionCollar {
    static constexpr char type = 'J';
    Header header;
    Stock stock;
    Price4 reference_price;
    Price4 upper_price;
    Price4 lower_price;
    std::uint32_t extension;

    bool operator==(const AuctionCollar&) const = default;
};

struct OperationalHalt {
    static constexpr char type = 'h';
    Header header;
    Stock stock;
    char market_code;
    char action;

    bool operator==(const OperationalHalt&) const = default;
};

struct AddOrder {
    static constexpr char type = 'A';
    Header header;
    std::uint64_t order_reference;
    char side;
    std::uint32_t shares;
    Stock stock;
    Price4 price;

    bool operator==(const AddOrder&) const = default;
};

struct AddOrderWithMpid {
    static constexpr char type = 'F';
    Header header;
    std::uint64_t order_reference;
    char side;
    std::uint32_t shares;
    Stock stock;
    Price4 price;
    Mpid attribution;

    bool operator==(const AddOrderWithMpid&) const = default;
};

struct OrderExecuted {
    static constexpr char type = 'E';
    Header header;
    std::uint64_t order_reference;
    std::uint32_t executed_shares;
    std::uint64_t match_number;

    bool operator==(const OrderExecuted&) const = default;
};

struct OrderExecutedWithPrice {
    static constexpr char type = 'C';
    Header header;
    std::uint64_t order_reference;
    std::uint32_t executed_shares;
    std::uint64_t match_number;
    char printable;
    Price4 execution_price;

    bool operator==(const OrderExecutedWithPrice&) const = default;
};

struct OrderCancel {
    static constexpr char type = 'X';
    Header header;
    std::uint64_t order_reference;
    std::uint32_t cancelled_shares;

    bool operator==(const OrderCancel&) const = default;
};

struct OrderDelete {
    static constexpr char type = 'D';
    Header header;
    std::uint64_t order_reference;

    bool operator==(const OrderDelete&) const = default;
};

struct OrderReplace {
    static constexpr char type = 'U';
    Header header;
    std::uint64_t original_reference;
    std::uint64_t new_reference;
    std::uint32_t shares;
    Price4 price;

    bool operator==(const OrderReplace&) const = default;
};

struct Trade {
    static constexpr char type = 'P';
    Header header;
    std::uint64_t order_reference;
    char side;
    std::uint32_t shares;
    Stock stock;
    Price4 price;
    std::uint64_t match_number;

    bool operator==(const Trade&) const = default;
};

struct CrossTrade {
    static constexpr char type = 'Q';
    Header header;
    std::uint64_t shares;
    Stock stock;
    Price4 cross_price;
    std::uint64_t match_number;
    char cross_type;

    bool operator==(const CrossTrade&) const = default;
};

struct BrokenTrade {
    static constexpr char type = 'B';
    Header header;
    std::uint64_t match_number;

    bool operator==(const BrokenTrade&) const = default;
};

struct OrderImbalance {
    static constexpr char type = 'I';
    Header header;
    std::uint64_t paired_shares;
    std::uint64_t imbalance_shares;
    char imbalance_direction;
    Stock stock;
    Price4 far_price;
    Price4 near_price;
    Price4 current_reference_price;
    char cross_type;
    char price_variation_indicator;

    bool operator==(const OrderImbalance&) const = default;
};

struct RetailPriceImprovement {
    static constexpr char type = 'N';
    Header header;
    Stock stock;
    char interest_flag;

    bool operator==(const RetailPriceImprovement&) const = default;
};

struct DirectListing {
    static constexpr char type = 'O';
    Header header;
    Stock stock;
    char open_eligibility;
    Price4 minimum_price;
    Price4 maximum_price;
    Price4 near_execution_price;
    std::uint64_t near_execution_time;
    Price4 lower_collar;
    Price4 upper_collar;

    bool operator==(const DirectListing&) const = default;
};

}  // namespace itch
