#pragma once

#include "itch/messages.hpp"

#include <cstddef>
#include <span>
#include <variant>

namespace reference {

using Bytes = std::span<const std::byte>;
using Message = std::variant<std::monostate,
    itch::SystemEvent, itch::StockDirectory, itch::StockTradingAction, itch::RegSho,
    itch::MarketParticipantPosition, itch::MwcbDeclineLevel, itch::MwcbStatus,
    itch::IpoQuotingPeriod, itch::AuctionCollar, itch::OperationalHalt,
    itch::AddOrder, itch::AddOrderWithMpid, itch::OrderExecuted, itch::OrderExecutedWithPrice,
    itch::OrderCancel, itch::OrderDelete, itch::OrderReplace, itch::Trade, itch::CrossTrade,
    itch::BrokenTrade, itch::OrderImbalance, itch::RetailPriceImprovement, itch::DirectListing>;

// Standalone spec decoder. Invalid type or size returns monostate.
[[nodiscard]] Message decode(Bytes payload) noexcept;

// Read and validate exactly the requested prefix before starting the receiver.
[[nodiscard]] Bytes prefix(Bytes file, std::uint64_t count);

}  // namespace reference
