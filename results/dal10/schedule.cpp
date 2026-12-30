// Offline demand of the captured feed at MTU 1500. No measured performance.
#include "replay/plan.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <deque>
#include <iostream>
#include <string_view>

namespace {
void analyze(std::string_view name, const replay::Source& source, int rate = 0) {
    replay::Packetizer packets(source, rate ? replay::Pacing{replay::Mode::fixed_rate, double(rate)}
                                           : replay::Pacing{});
    std::int64_t free_at = 0, wait = 0;
    std::deque<std::int64_t> window;
    std::size_t count = 0, peak = 0;
    while (!packets.empty()) {
        const auto packet = packets.next();
        ++count;
        // Count send deadlines in a sliding 1 ms window (t - 1 ms, t].
        while (!window.empty() && packet.due_ns - window.front() >= 1'000'000) window.pop_front();
        window.push_back(packet.due_ns);
        peak = std::max(peak, window.size());

        // One bit-time = 0.1 ns on 10 GbE. Include Mold, UDP, IPv4,
        // Ethernet header, FCS, preamble and interpacket gap. No controls.
        const auto due = packet.due_ns * 10;
        wait = std::max(wait, free_at - due);
        free_at = std::max(free_at, due) + 8 * (86 + std::int64_t(packet.blocks.size()));
    }
    std::cout << name << ' ' << rate << ' ' << source.messages << ' ' << count << ' '
              << peak << ' ' << wait / 10 << '.' << wait % 10 << '\n';
}
}

int main(int argc, char** argv) {
    if (argc != 2) return 1;
    const int fd = open(argv[1], O_RDONLY);
    struct stat s{};
    if (fd < 0 || fstat(fd, &s) || s.st_size != 8251407909LL) return 1;
    const auto len = static_cast<std::size_t>(s.st_size);
    void* src = mmap(nullptr, len, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (src == MAP_FAILED) return 1;
    const replay::Bytes all(static_cast<const std::byte*>(src), len);
    const auto day = replay::inspect(all, 1472, 0, replay::Mode::fixed_rate);
    if (day.messages != 268744780 || day.packed.size() != 5746639) return 1;
    std::cout << "input fixed_mps messages packets peak_packets_in_1ms max_10gbe_serialization_wait_ns\n";
    for (int rate : {5, 10, 12, 14, 15, 16, 18, 20, 21, 22, 23, 24, 25, 30})
        analyze("packed", day, rate * 1'000'000);
    analyze("regular", replay::inspect(all.subspan(2900020028, 1869636), 1472));
    analyze("open", replay::inspect(all.subspan(226690229, 19832900), 1472));
    analyze("close", replay::inspect(all.subspan(8181969927, 22354929), 1472));
    munmap(src, len);
}
