// Linux development probe. No socket, decompression or round-trip verifier.
#include "replay/linux.hpp"
#include "receive/sinks.hpp"

#include <sys/resource.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <iostream>
#include <string_view>
#include <vector>

namespace {
using namespace replay;

std::int64_t thread_ns() {
    timespec t{};
    checked(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t), "clock_gettime");
    return t.tv_sec * 1'000'000'000LL + t.tv_nsec;
}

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

// Prepare complete Mold datagrams once. Only the shared handler and a
// production sink run inside the measured loop.
struct Datagrams {
    std::vector<std::byte> wire;
    std::vector<std::uint16_t> lengths;

    void prepare(const Source& source, Mode mode) {
        Packetizer stream(source, {mode, 1});
        while (!stream.empty()) {
            const auto packet = stream.next();
            append(packet.sequence, packet.count, packet.blocks);
        }
        append(source.messages + 1, mold::end_of_session, {});
    }

    void append(std::uint64_t sequence, std::uint16_t count, Bytes blocks) {
        const auto offset = wire.size();
        const auto length = mold::header_size + blocks.size();
        lengths.push_back(static_cast<std::uint16_t>(length));
        wire.resize(offset + length);
        auto* p = wire.data() + offset;
        mold::write_header(std::span<std::byte, mold::header_size>(p, mold::header_size), {{}, sequence, count});
        if (!blocks.empty()) std::memcpy(p + mold::header_size, blocks.data(), blocks.size());
    }

    std::uint64_t handle(std::uint64_t expected, auto& sink) const {
        feed::Handler handler({}, expected);
        const auto* p = wire.data();
        for (const auto length : lengths) {
            handler.packet({p, length}, sink);
            p += length;
        }
        consume(handler);
        if (!handler.clean() || handler.end_markers != 1) throw std::runtime_error("invalid replay");
        return handler.messages;
    }
};
}  // namespace

int main(int argc, char** argv) try {
    if (argc < 3 || argc > 5) {
        throw std::runtime_error("usage: hot-path FILE decode|inspect|[handle-|clock-]timed|[handle-|clock-]packed "
                                 "[passes] [limit]");
    }
    const File file(argv[1]);
    const std::string_view mode = argv[2];
    const auto passes = argc >= 4 ? number<int>(argv[3], 1, 10000) : 1;
    const auto limit = argc == 5 ? number<std::uint64_t>(argv[4], 1, UINT64_MAX) : 0;
    const bool clocked = mode == "clock-timed" || mode == "clock-packed";
    const auto packing = mode.ends_with("packed") ? Mode::unlimited : Mode::exchange_time;
    const Source source = inspect(file.bytes(), mtu_payload, limit, packing);
    Datagrams packets;
    if (clocked || mode == "handle-timed" || mode == "handle-packed") packets.prepare(source, packing);
    auto run = [&](auto& sink) {
        if (!packets.lengths.empty()) return packets.handle(source.messages, sink);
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
    using Clock = std::chrono::steady_clock;
    using Ns = std::chrono::nanoseconds;
    std::int64_t elapsed = 0, cpu = 0;
    long faults = 0;
    udp::Throughput throughput;
    for (int i = 0; i <= passes; ++i) {
        // A fixed, valid origin isolates the cost of the end stamp and
        // sample store. Never interpret these values as packet latency.
        udp::TimedDecode<CLOCK_MONOTONIC> timed(clocked ? source.messages : 0);
        timed.arrival_ns = 1;
        rusage before{}, after{};
        checked(getrusage(RUSAGE_SELF, &before), "getrusage");
        const auto cpu_start = thread_ns();
        const auto start = Clock::now();
        const auto count = clocked ? run(timed) : run(throughput);
        // Keep stores to the sample buffer observable without reporting a distribution.
        if (clocked) asm volatile("" : : "m"(timed) : "memory");
        const auto wall_ns = std::chrono::duration_cast<Ns>(Clock::now() - start).count();
        const auto cpu_ns = thread_ns() - cpu_start;
        checked(getrusage(RUSAGE_SELF, &after), "getrusage");
        if (count != source.messages || (clocked && !timed.complete())) throw std::runtime_error("count mismatch");
        if (!i) continue;  // warmup
        elapsed += wall_ns;
        cpu += cpu_ns;
        faults += after.ru_majflt - before.ru_majflt;
    }
    const double total = passes * static_cast<double>(source.messages);
    std::cout << mode << ' ' << source.messages << ' ' << passes << ' ' << elapsed
              << ' ' << std::fixed << static_cast<double>(elapsed) / total << ' ' << faults
              << ' ' << static_cast<double>(cpu) / total << '\n';
    if (faults) throw std::runtime_error("major page fault during timing");
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
