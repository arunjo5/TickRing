#pragma once

#include "itch/messages.hpp"

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace audit {
namespace detail {

inline void append(std::byte*& out, std::integral auto value) noexcept {
    const auto bits = static_cast<std::uint64_t>(value);
    for (auto i = sizeof(value); i != 0; --i) {
        *out++ = static_cast<std::byte>(bits >> (8 * (i - 1)));
    }
}

template <std::size_t N>
void append(std::byte*& out, const std::array<char, N>& text) noexcept {
    std::memcpy(out, text.data(), N);
    out += N;
}

// Rebuild sequentially so the decoder's offsets and load helpers aren't part of the check.
template <class... Fields>
bool compare(std::span<const std::byte> payload, const Fields&... fields) noexcept {
    std::array<std::byte, (sizeof(Fields) + ...)> encoded;
    auto* out = encoded.data();
    (append(out, fields), ...);
    const auto size = static_cast<std::size_t>(out - encoded.data());
    return payload.size() == size && std::memcmp(payload.data(), encoded.data(), size) == 0;
}

}  // namespace detail

template <class Message>
[[nodiscard]] bool matches_wire(const Message& m, std::span<const std::byte> payload) noexcept {
    constexpr char type = Message::type;
    const auto& h = m.header;
    // A nonzero high bit outside the six-byte timestamp would be lost on re-encoding.
    if (h.timestamp_ns >> 48) {
        return false;
    }
    const auto check = [&](const auto&... body) noexcept {
        return detail::compare(payload, type, h.stock_locate, h.tracking_number,
                               static_cast<std::uint16_t>(h.timestamp_ns >> 32),
                               static_cast<std::uint32_t>(h.timestamp_ns), body...);
    };

    if constexpr (type == 'S') {
        return check(m.event_code);
    } else if constexpr (type == 'R') {
        return check(m.stock, m.market_category, m.financial_status, m.round_lot_size,
                     m.round_lots_only, m.issue_classification, m.issue_subtype, m.authenticity,
                     m.short_sale_threshold, m.ipo_flag, m.luld_tier, m.etp_flag,
                     m.etp_leverage_factor, m.inverse_indicator);
    } else if constexpr (type == 'H') {
        return check(m.stock, m.trading_state, m.reserved, m.reason);
    } else if constexpr (type == 'Y') {
        return check(m.stock, m.action);
    } else if constexpr (type == 'L') {
        return check(m.mpid, m.stock, m.primary_market_maker, m.market_maker_mode, m.participant_state);
    } else if constexpr (type == 'V') {
        return check(m.level_1, m.level_2, m.level_3);
    } else if constexpr (type == 'W') {
        return check(m.breached_level);
    } else if constexpr (type == 'K') {
        return check(m.stock, m.release_time_seconds, m.release_qualifier, m.ipo_price);
    } else if constexpr (type == 'J') {
        return check(m.stock, m.reference_price, m.upper_price, m.lower_price, m.extension);
    } else if constexpr (type == 'h') {
        return check(m.stock, m.market_code, m.action);
    } else if constexpr (type == 'A') {
        return check(m.order_reference, m.side, m.shares, m.stock, m.price);
    } else if constexpr (type == 'F') {
        return check(m.order_reference, m.side, m.shares, m.stock, m.price, m.attribution);
    } else if constexpr (type == 'E') {
        return check(m.order_reference, m.executed_shares, m.match_number);
    } else if constexpr (type == 'C') {
        return check(m.order_reference, m.executed_shares, m.match_number, m.printable,
                     m.execution_price);
    } else if constexpr (type == 'X') {
        return check(m.order_reference, m.cancelled_shares);
    } else if constexpr (type == 'D') {
        return check(m.order_reference);
    } else if constexpr (type == 'U') {
        return check(m.original_reference, m.new_reference, m.shares, m.price);
    } else if constexpr (type == 'P') {
        return check(m.order_reference, m.side, m.shares, m.stock, m.price, m.match_number);
    } else if constexpr (type == 'Q') {
        return check(m.shares, m.stock, m.cross_price, m.match_number, m.cross_type);
    } else if constexpr (type == 'B') {
        return check(m.match_number);
    } else if constexpr (type == 'I') {
        return check(m.paired_shares, m.imbalance_shares, m.imbalance_direction, m.stock,
                     m.far_price, m.near_price, m.current_reference_price, m.cross_type,
                     m.price_variation_indicator);
    } else if constexpr (type == 'N') {
        return check(m.stock, m.interest_flag);
    } else if constexpr (type == 'O') {
        return check(m.stock, m.open_eligibility, m.minimum_price, m.maximum_price,
                     m.near_execution_price, m.near_execution_time, m.lower_collar, m.upper_collar);
    } else {
        static_assert(sizeof(Message) == 0, "Missing ITCH round-trip check");
    }
}

}  // namespace audit
