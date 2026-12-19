#pragma once

#include "itch/messages.hpp"

#include <bit>
#include <cstddef>
#include <cstring>
#include <span>
#include <type_traits>

namespace itch {

enum class Error { none, empty_message, unknown_type, wrong_length };

namespace detail {

static_assert(std::endian::native == std::endian::little ||
              std::endian::native == std::endian::big);
static_assert(sizeof(Stock) == 8 && sizeof(Mpid) == 4 && sizeof(std::array<char, 2>) == 2);

// Fixed-width memcpy works at any alignment and does not alias a wire buffer
// as a C++ object. Only multi-byte integer fields need a byte swap.
template <class T>
T take(const std::byte*& cursor) noexcept {
    T value;
    std::memcpy(&value, cursor, sizeof(T));
    cursor += sizeof(T);
    if constexpr (std::endian::native == std::endian::little) {
        if constexpr (std::is_same_v<T, std::uint16_t>) return __builtin_bswap16(value);
        if constexpr (std::is_same_v<T, std::uint32_t>) return __builtin_bswap32(value);
        if constexpr (std::is_same_v<T, std::uint64_t>) return __builtin_bswap64(value);
    }
    return value;
}

// The same list of field widths drives the length check and every body read.
// List initialization sequences the reads from left to right.
template <class Message, class... Fields>
Error parse(std::span<const std::byte> bytes, auto& receive) {
    constexpr std::size_t length = (11 + ... + sizeof(Fields));
    if (bytes.size() != length) return Error::wrong_length;

    auto p = bytes.data() + 1;
    const auto locate = take<std::uint16_t>(p);
    const auto tracking = take<std::uint16_t>(p);
    const std::uint64_t high = take<std::uint16_t>(p);
    const auto timestamp = (high << 32) | take<std::uint32_t>(p);
    receive(Message{Header{locate, tracking, timestamp}, take<Fields>(p)...});
    return Error::none;
}

}  // namespace detail

// Decode exactly one ITCH payload, excluding any transport or file length.
// A valid payload produces one typed value. Errors never invoke the receiver.
[[nodiscard]] inline Error decode(std::span<const std::byte> bytes, auto&& receive) {
    using detail::parse;
    using u32 = std::uint32_t;
    using u64 = std::uint64_t;
    using Subtype = std::array<char, 2>;
    using Reason = std::array<char, 4>;

    if (bytes.empty()) return Error::empty_message;

    switch (std::to_integer<unsigned char>(bytes.front())) {
    case SystemEvent::type:
        return parse<SystemEvent, char>(bytes, receive);
    case StockDirectory::type:
        return parse<StockDirectory, Stock, char, char, u32, char, char, Subtype,
                     char, char, char, char, char, u32, char>(bytes, receive);
    case StockTradingAction::type:
        return parse<StockTradingAction, Stock, char, char, Reason>(bytes, receive);
    case RegSho::type:
        return parse<RegSho, Stock, char>(bytes, receive);
    case MarketParticipantPosition::type:
        return parse<MarketParticipantPosition, Mpid, Stock, char, char, char>(bytes, receive);
    case MwcbDeclineLevel::type:
        return parse<MwcbDeclineLevel, Price8, Price8, Price8>(bytes, receive);
    case MwcbStatus::type:
        return parse<MwcbStatus, char>(bytes, receive);
    case IpoQuotingPeriod::type:
        return parse<IpoQuotingPeriod, Stock, u32, char, Price4>(bytes, receive);
    case AuctionCollar::type:
        return parse<AuctionCollar, Stock, Price4, Price4, Price4, u32>(bytes, receive);
    case OperationalHalt::type:
        return parse<OperationalHalt, Stock, char, char>(bytes, receive);
    case AddOrder::type:
        return parse<AddOrder, u64, char, u32, Stock, Price4>(bytes, receive);
    case AddOrderWithMpid::type:
        return parse<AddOrderWithMpid, u64, char, u32, Stock, Price4, Mpid>(bytes, receive);
    case OrderExecuted::type:
        return parse<OrderExecuted, u64, u32, u64>(bytes, receive);
    case OrderExecutedWithPrice::type:
        return parse<OrderExecutedWithPrice, u64, u32, u64, char, Price4>(bytes, receive);
    case OrderCancel::type:
        return parse<OrderCancel, u64, u32>(bytes, receive);
    case OrderDelete::type:
        return parse<OrderDelete, u64>(bytes, receive);
    case OrderReplace::type:
        return parse<OrderReplace, u64, u64, u32, Price4>(bytes, receive);
    case Trade::type:
        return parse<Trade, u64, char, u32, Stock, Price4, u64>(bytes, receive);
    case CrossTrade::type:
        return parse<CrossTrade, u64, Stock, Price4, u64, char>(bytes, receive);
    case BrokenTrade::type:
        return parse<BrokenTrade, u64>(bytes, receive);
    case OrderImbalance::type:
        return parse<OrderImbalance, u64, u64, char, Stock, Price4, Price4, Price4,
                     char, char>(bytes, receive);
    case RetailPriceImprovement::type:
        return parse<RetailPriceImprovement, Stock, char>(bytes, receive);
    case DirectListing::type:
        return parse<DirectListing, Stock, char, Price4, Price4, Price4, u64, Price4,
                     Price4>(bytes, receive);
    default:
        return Error::unknown_type;
    }
}

}  // namespace itch
