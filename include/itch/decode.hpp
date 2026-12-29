#pragma once

#include "itch/messages.hpp"

#include <array>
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

}  // namespace detail

inline constexpr std::size_t header_size = 11;

// ITCH bytes 3..10 contain the tracking number and timestamp. This unaligned
// read stays inside the header even for a 12-byte System Event.
[[nodiscard]] inline Header read_header(std::span<const std::byte, header_size> bytes) noexcept {
    const auto* p = bytes.data() + 1;
    const auto locate = detail::take<std::uint16_t>(p);
    const auto packed = detail::take<std::uint64_t>(p);
    return {locate, static_cast<std::uint16_t>(packed >> 48), packed & 0xffffffffffffULL};
}

namespace detail {

template <class Message, class... Fields>
struct Layout {
    static constexpr std::size_t size = (header_size + ... + sizeof(Fields));

    static Error decode(std::span<const std::byte> bytes, auto& receive) {
        if (bytes.size() != size) return Error::wrong_length;
        const auto* p = bytes.data() + header_size;
        // List initialization sequences the field reads from left to right.
        receive(Message{read_header(bytes.first<header_size>()), take<Fields>(p)...});
        return Error::none;
    }
};

// The decoder and the replay length table share a single field list per type.
constexpr auto visit_other_layout(unsigned char type, auto visit, auto unknown) {
    using u32 = std::uint32_t;
    using u64 = std::uint64_t;
    using Subtype = std::array<char, 2>;
    using Reason = std::array<char, 4>;

    switch (type) {
    case SystemEvent::type:
        return visit(Layout<SystemEvent, char>{});
    case StockDirectory::type:
        return visit(Layout<StockDirectory, Stock, char, char, u32, char, char, Subtype,
                            char, char, char, char, char, u32, char>{});
    case StockTradingAction::type:
        return visit(Layout<StockTradingAction, Stock, char, char, Reason>{});
    case RegSho::type:
        return visit(Layout<RegSho, Stock, char>{});
    case MarketParticipantPosition::type:
        return visit(Layout<MarketParticipantPosition, Mpid, Stock, char, char, char>{});
    case MwcbDeclineLevel::type:
        return visit(Layout<MwcbDeclineLevel, Price8, Price8, Price8>{});
    case MwcbStatus::type:
        return visit(Layout<MwcbStatus, char>{});
    case IpoQuotingPeriod::type:
        return visit(Layout<IpoQuotingPeriod, Stock, u32, char, Price4>{});
    case AuctionCollar::type:
        return visit(Layout<AuctionCollar, Stock, Price4, Price4, Price4, u32>{});
    case OperationalHalt::type:
        return visit(Layout<OperationalHalt, Stock, char, char>{});
    case AddOrderWithMpid::type:
        return visit(Layout<AddOrderWithMpid, u64, char, u32, Stock, Price4, Mpid>{});
    case OrderExecuted::type:
        return visit(Layout<OrderExecuted, u64, u32, u64>{});
    case OrderExecutedWithPrice::type:
        return visit(Layout<OrderExecutedWithPrice, u64, u32, u64, char, Price4>{});
    case OrderCancel::type:
        return visit(Layout<OrderCancel, u64, u32>{});
    case OrderReplace::type:
        return visit(Layout<OrderReplace, u64, u64, u32, Price4>{});
    case Trade::type:
        return visit(Layout<Trade, u64, char, u32, Stock, Price4, u64>{});
    case CrossTrade::type:
        return visit(Layout<CrossTrade, u64, Stock, Price4, u64, char>{});
    case BrokenTrade::type:
        return visit(Layout<BrokenTrade, u64>{});
    case OrderImbalance::type:
        return visit(Layout<OrderImbalance, u64, u64, char, Stock, Price4, Price4, Price4,
                            char, char>{});
    case RetailPriceImprovement::type:
        return visit(Layout<RetailPriceImprovement, Stock, char>{});
    case DirectListing::type:
        return visit(Layout<DirectListing, Stock, char, Price4, Price4, Price4, u64, Price4,
                            Price4>{});
    default:
        return unknown;
    }
}

constexpr auto visit_layout(unsigned char type, auto visit, auto unknown) {
    using u32 = std::uint32_t;
    using u64 = std::uint64_t;
    // Keep this dispatcher small enough to inline into the packet loop.
    // Add and delete account for 86% of the pinned day.
    if (type == AddOrder::type) {
        return visit(Layout<AddOrder, u64, char, u32, Stock, Price4>{});
    }
    if (type == OrderDelete::type) {
        return visit(Layout<OrderDelete, u64>{});
    }
    return visit_other_layout(type, visit, unknown);
}

inline constexpr auto lengths = [] {
    // List initialization fails to compile if a new layout exceeds 255
    // bytes. The validated replay cursor relies on this upper bound.
    std::array<std::uint8_t, 256> result{};
    for (std::size_t i = 0; i < result.size(); ++i) {
        result[i] = visit_layout(static_cast<unsigned char>(i),
                                 [](auto layout) { return std::uint8_t{layout.size}; },
                                 std::uint8_t{0});
    }
    return result;
}();

}  // namespace detail

// Zero denotes an unknown type. This also lets replay validate the whole
// file without dispatching the body decoder just to obtain each timestamp.
[[nodiscard]] constexpr std::size_t wire_size(std::byte type) noexcept {
    return detail::lengths[std::to_integer<unsigned char>(type)];
}

// Decode exactly one ITCH payload, excluding any transport or file length.
// A valid payload produces one typed value. Errors never invoke the receiver.
[[nodiscard]] inline Error decode(std::span<const std::byte> bytes, auto&& receive) {
    if (bytes.empty()) return Error::empty_message;
    return detail::visit_layout(std::to_integer<unsigned char>(bytes.front()),
        [&](auto layout) { return layout.decode(bytes, receive); }, Error::unknown_type);
}

}  // namespace itch
