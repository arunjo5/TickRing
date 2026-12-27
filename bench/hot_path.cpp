// Linux development probe. No socket, decompression or round-trip verifier.
#include "replay/linux.hpp"

#include <sys/resource.h>

#include <chrono>
#include <iostream>
#include <string_view>

namespace {
using namespace replay;

// Require every field to be materialized without timing a hash, an order book,
// or a function call. GCC/Clang treat the entire object as input to this asm.
inline void consume(const auto& value) {
    asm volatile("" : : "m"(value));
}

std::uint64_t decode_all(Bytes bytes) {
    std::uint64_t count = 0;
    while (!bytes.empty()) {
        const auto size = block_size(bytes.data());  // validated before the run
        const auto result = itch::decode(bytes.subspan(2, size - 2), [](const auto& msg) {
            consume(msg);
        });
        if (result != itch::Error::none) throw std::runtime_error("decode failed");
        bytes = bytes.subspan(size);
        ++count;
    }
    return count;
}

std::uint64_t packetize(const Source& input, Mode mode) {
    Packetizer stream(input, {mode, 1});
    std::uint64_t total = 0;
    while (!stream.empty()) {
        const auto packet = stream.next();
        consume(packet);
        total += packet.count;
    }
    return total;
}
}  // namespace

int main(int argc, char** argv) try {
    if (argc < 3 || argc > 5) {
        throw std::runtime_error("usage: hot-path FILE decode|inspect|timed|packed [passes] [limit]");
    }
    const File file(argv[1]);
    const std::string_view mode = argv[2];
    const auto passes = argc >= 4 ? number<int>(argv[3], 1, 10000) : 1;
    const auto limit = argc == 5 ? number<std::uint64_t>(argv[4], 1, UINT64_MAX) : 0;
    const auto packing = mode == "packed" ? Mode::unlimited : Mode::exchange_time;
    const Source source = inspect(file.bytes(), mtu_payload, limit, packing);
    auto run = [&] {
        if (mode == "decode") return decode_all(source.bytes);
        if (mode == "inspect") {
            const auto result = inspect(source.bytes, mtu_payload);
            consume(result);
            return result.messages;
        }
        if (mode == "timed") return packetize(source, Mode::exchange_time);
        if (mode == "packed") return packetize(source, Mode::unlimited);
        throw std::runtime_error("unknown benchmark");
    };
    if (run() != source.messages) throw std::runtime_error("warmup count mismatch");

    using Clock = std::chrono::steady_clock;
    using Ns = std::chrono::nanoseconds;
    rusage before{}, after{};
    checked(getrusage(RUSAGE_SELF, &before), "getrusage");
    const auto start = Clock::now();
    for (int i = 0; i < passes; ++i) {
        if (run() != source.messages) throw std::runtime_error("count mismatch");
    }
    const auto elapsed = std::chrono::duration_cast<Ns>(Clock::now() - start).count();
    checked(getrusage(RUSAGE_SELF, &after), "getrusage");
    const auto faults = after.ru_majflt - before.ru_majflt;
    std::cout << mode << ' ' << source.messages << ' ' << passes << ' ' << elapsed
              << ' ' << std::fixed << static_cast<double>(elapsed) / passes / static_cast<double>(source.messages)
              << ' ' << faults << '\n';
    if (faults) throw std::runtime_error("major page fault during timing");
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
