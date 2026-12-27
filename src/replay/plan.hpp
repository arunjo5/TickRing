#pragma once

#include "itch/decode.hpp"
#include "mold/packet.hpp"

#include <cmath>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace replay {

using Bytes = std::span<const std::byte>;

enum class Mode { exchange_time, fixed_rate, unlimited };

struct Pacing {
    Mode mode = Mode::exchange_time;
    double value = 1.0;

    // Absolute offsets from the first send epoch. Computing each from the
    // original counter avoids accumulating per-packet rounding error.
    std::int64_t deadline(std::uint64_t elapsed_ns, std::uint64_t messages) const {
        if (mode == Mode::unlimited) return 0;
        if (mode == Mode::exchange_time && value == 1.0) {
            return static_cast<std::int64_t>(elapsed_ns);
        }
        const double ns = mode == Mode::exchange_time
            ? static_cast<double>(elapsed_ns) / value
            : static_cast<double>(messages) * 1e9 / value;
        if (!(ns >= 0 && ns < 4e18)) throw std::runtime_error("replay duration out of range");
        return static_cast<std::int64_t>(std::ceil(ns));
    }
};

struct Source {
    struct Group {
        std::uint16_t bytes;
        std::uint16_t count;
    };

    Bytes bytes;
    std::uint64_t messages;
    std::uint64_t first_ns;
    std::uint64_t last_ns;
    std::size_t capacity;
    std::vector<Group> packed;
};

// The file's length prefixes already have MoldUDP64's message-block format.
inline std::size_t block_size(const std::byte* p) noexcept {
    return 2 + 256 * std::to_integer<std::size_t>(p[0]) + std::to_integer<std::size_t>(p[1]);
}

// The caller has checked the block length, including the ITCH header.
inline std::uint64_t timestamp(const std::byte* block) noexcept {
    return itch::read_header(std::span<const std::byte, itch::header_size>(
        block + 2, itch::header_size)).timestamp_ns;
}

// Scan the requested prefix before opening the sender. The file must stay
// unchanged while mapped. Reading it here also warms the file-backed pages.
inline Source inspect(Bytes file, std::size_t payload, std::uint64_t limit = 0,
                      Mode mode = Mode::exchange_time) {
    if (payload <= mold::header_size || payload > UINT16_MAX) throw std::runtime_error("invalid payload cap");
    const auto capacity = payload - mold::header_size;
    std::vector<Source::Group> packed;
    Source::Group group{};
    std::uint64_t count = 0, first = 0, last = 0;
    std::size_t offset = 0;
    auto fail = [&](const char* why) {
        throw std::runtime_error("input byte " + std::to_string(offset) + ": " + why);
    };
    while (offset < file.size() && (!limit || count < limit)) {
        const auto rest = file.subspan(offset);
        if (rest.size() < 2) fail("truncated ITCH length");
        const auto size = block_size(rest.data());
        if (size > rest.size()) fail("truncated ITCH payload");
        if (mold::header_size + size > payload) fail("message exceeds UDP payload cap");
        if (size < 2 + itch::header_size || itch::wire_size(rest[2]) != size - 2) {
            fail("invalid ITCH message");
        }
        const auto stamp = timestamp(rest.data());
        if (stamp < last) fail("exchange timestamps out of order");
        // Packed replays need only the size and count of each contiguous
        // slice. Compute them while validation already has the lengths hot.
        if (mode != Mode::exchange_time) {
            if (group.bytes + size > capacity) {
                packed.push_back(group);
                group = {};
            }
            group.bytes = static_cast<std::uint16_t>(group.bytes + size);
            ++group.count;
        }
        if (count == 0) first = stamp;
        last = stamp;
        ++count;
        offset += size;
    }
    if (!count) fail("empty ITCH file");
    if (limit && count < limit) fail("fewer records than --limit");
    if (group.count) packed.push_back(group);
    return {file.first(offset), count, first, last, capacity, std::move(packed)};
}

struct Packet {
    Bytes blocks;
    std::uint64_t sequence;
    std::uint16_t count;
    std::int64_t due_ns;
};

// The source and mapped bytes must outlive this cursor. Exchange-time
// replay streams groups on demand, avoiding a table of nearly one per tick.
class Packetizer {
public:
    Packetizer(const Source& source, Pacing pacing)
        : remaining_(source.bytes), packed_(source.packed), capacity_(source.capacity),
          first_(source.first_ns), pacing_(pacing) {
        if (packed_.empty() != (pacing.mode == Mode::exchange_time)) {
            throw std::invalid_argument("packet plan does not match replay mode");
        }
    }
    Packetizer(Source&&, Pacing) = delete;

    [[nodiscard]] bool empty() const { return remaining_.empty(); }

    // inspect() guarantees each block fits by itself under this payload cap.
    Packet next() {
        if (!packed_.empty()) {
            const auto group = packed_.front();
            packed_ = packed_.subspan(1);
            return take(group.bytes, group.count, 0);
        }
        const auto* start = remaining_.data();
        const auto stamp = timestamp(start);
        std::size_t size = validated_size(start);
        std::uint16_t count = 1;
        while (size < remaining_.size()) {
            const auto* p = start + size;
            const auto bytes = validated_size(p);
            if (size + bytes > capacity_) break;
            // Never pull a future message forward to fill a datagram.
            if (timestamp(p) != stamp) break;
            size += bytes;
            ++count;
        }
        return take(size, count, stamp - first_);
    }

private:
    Packet take(std::size_t size, std::uint16_t count, std::uint64_t elapsed) {
        const auto blocks = remaining_.first(size);
        remaining_ = remaining_.subspan(size);
        const auto sequence = sent_ + 1;
        sent_ += count;
        return {blocks, sequence, count, pacing_.deadline(elapsed, sent_)};
    }

    // inspect() checked both length bytes against itch::wire_size. All
    // supported lengths fit in one byte, so the high byte is known zero.
    static std::size_t validated_size(const std::byte* p) noexcept {
        return 2u + std::to_integer<unsigned>(p[1]);
    }

    Bytes remaining_;
    std::span<const Source::Group> packed_;
    std::size_t capacity_;
    std::uint64_t first_;
    Pacing pacing_;
    std::uint64_t sent_ = 0;
};

}  // namespace replay
