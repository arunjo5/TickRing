#include "itch/decode.hpp"
#include "round_trip.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <span>
#include <string_view>

namespace {

// This verifier expects a complete, ordinary Nasdaq trading session.
constexpr std::string_view events = "OSQMEC";

struct Day {
    std::array<std::uint64_t, 256> by_type{};
    std::uint64_t records = 0;
    std::uint64_t offset = 0;
    std::size_t next_event = 0;

    std::string_view check(std::span<const std::byte> payload) {
        if (next_event == events.size()) return "data after End of Messages";

        std::string_view issue;
        const auto error = itch::decode(payload, [&]<class Message>(const Message& message) {
            if (!audit::matches_wire(message, payload)) {
                issue = "decoded fields differ from wire bytes";
                return;
            }
            if constexpr (Message::type == itch::SystemEvent::type) {
                if (message.event_code != events[next_event]) {
                    issue = "unexpected system event";
                    return;
                }
                ++next_event;
            } else if (records == 0) {
                issue = "expected Start of Messages";
                return;
            }
            ++by_type[static_cast<unsigned char>(Message::type)];
        });

        switch (error) {
        case itch::Error::none: return issue;
        case itch::Error::empty_message: return "empty ITCH message";
        case itch::Error::unknown_type: return "unknown ITCH type";
        case itch::Error::wrong_length: return "wrong ITCH length";
        }
        return "decode failure";
    }

    int fail(std::string_view why) const {
        std::cerr << "record " << records + 1 << ", byte " << offset << ": " << why << '\n';
        return 1;
    }
};

}  // namespace

int main(int argc, char**) {
    if (argc != 1) {
        std::cerr << "usage: itch-verify < uncompressed-itch-file\n";
        return 2;
    }

    Day day;
    // Read whole batches and borrow payloads directly from the buffer. Even
    // the largest two-byte length plus its prefix fits with room to refill.
    std::array<std::byte, 128 * 1024> buffer;
    std::size_t kept = 0;
    for (;;) {
        const auto count = std::fread(buffer.data() + kept, 1, buffer.size() - kept, stdin);
        std::span<const std::byte> rest{buffer.data(), kept + count};
        while (rest.size() >= 2) {
            const auto size = 256 * std::to_integer<std::size_t>(rest[0])
                            + std::to_integer<std::size_t>(rest[1]);
            if (rest.size() < 2 + size) break;
            const auto payload = rest.subspan(2, size);
            if (const auto issue = day.check(payload); !issue.empty()) {
                std::cerr << "length " << size;
                if (size > 0) std::cerr << ", type byte " << std::to_integer<unsigned>(payload[0]);
                std::cerr << ", ";
                return day.fail(issue);
            }
            ++day.records;
            day.offset += 2 + size;
            rest = rest.subspan(2 + size);
        }
        if (std::ferror(stdin)) return day.fail("input error");
        if (std::feof(stdin)) {
            if (rest.size() == 1) return day.fail("truncated length prefix");
            if (!rest.empty()) return day.fail("truncated ITCH payload");
            break;
        }
        // Only the final record can straddle a read, including its prefix.
        kept = rest.size();
        if (kept) std::memmove(buffer.data(), rest.data(), kept);
    }

    if (day.next_event != events.size()) return day.fail("incomplete system event sequence");
    std::cout << "messages " << day.records << "\nfile_bytes " << day.offset
              << "\nsystem_events " << events << "\n";
    for (std::size_t i = 0; i < day.by_type.size(); ++i) {
        if (day.by_type[i] != 0) {
            std::cout << static_cast<char>(i) << ' ' << day.by_type[i] << '\n';
        }
    }
    return std::cout.flush() ? 0 : 1;
}
