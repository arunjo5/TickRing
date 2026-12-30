#pragma once

#include "linux.hpp"

#include <sys/prctl.h>
#include <sys/resource.h>

#include <array>
#include <bit>
#include <chrono>
#include <iostream>
#include <thread>

namespace replay {

// Packet-weighted dispatch lateness, separate from the receiver's per-message
// latency samples. Keep seven significant bits without allocating in the loop.
class Jitter {
    std::array<std::uint64_t, 128 + (64 - 7) * 64> bins_{};
    std::uint64_t count_ = 0;
    std::int64_t worst_ = 0;
    std::uint64_t over_10us_ = 0, over_100us_ = 0, over_1ms_ = 0;

public:
    void record(std::int64_t late) {
        if (late < 0) [[unlikely]] throw std::runtime_error("packet dispatched early");
        const auto ns = static_cast<std::uint64_t>(late);
        const auto bits = static_cast<unsigned>(std::bit_width(ns));
        const auto shift = bits > 7 ? bits - 7 : 0;
        ++bins_[64 * shift + (ns >> shift)];
        ++count_;
        over_10us_ += late > 10000;
        over_100us_ += late > 100000;
        over_1ms_ += late > 1000000;
        worst_ = std::max(worst_, late);
    }

    std::uint64_t upper(unsigned permille) const {
        auto rank = (count_ / 1000) * permille + ((count_ % 1000) * permille + 999) / 1000;
        for (std::size_t i = 0; i < bins_.size(); ++i) {
            if (rank <= bins_[i]) {
                const auto shift = i < 128 ? 0 : i / 64 - 1;
                return std::min<std::uint64_t>(((i - 64 * shift + 1) << shift) - 1, worst_);
            }
            rank -= bins_[i];
        }
        throw std::runtime_error("missing dispatch samples");
    }

    void report(std::uint64_t packets, std::string_view prefix = "sender") const {
        if (!packets || count_ != packets) throw std::runtime_error("incomplete dispatch timing");
        std::cout << prefix << "_late_over_10us " << over_10us_
                  << '\n' << prefix << "_late_over_100us " << over_100us_
                  << '\n' << prefix << "_late_over_1ms " << over_1ms_
                  << '\n' << prefix << "_max_late_ns " << worst_
                  << '\n' << prefix << "_lateness_samples " << count_
                  << '\n' << prefix << "_percentile_mode histogram_upper_bound"
                  << '\n' << prefix << "_p50_late_ns " << upper(500)
                  << '\n' << prefix << "_p99_late_ns " << upper(990)
                  << '\n' << prefix << "_p999_late_ns " << upper(999) << '\n';
    }
};

using Clock = std::chrono::steady_clock;
using Nanoseconds = std::chrono::nanoseconds;

// Both backends prepare the same packets, wait on the same absolute deadlines
// and timestamp a committed prefix once. A partial send never advances the
// first uncommitted packet. No allocation or virtual calls in dispatch.
template<class Sender>
void transmit(Sender& sender, const Options& o, const Source& source) {
    using namespace std::chrono_literals;
    constexpr auto spin_window = 250us;
    const bool timed = o.pacing.mode != Mode::unlimited;
    const auto target = o.pacing.deadline(source.last_ns - source.first_ns, source.messages);
    if (timed) checked(::prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL), "PR_SET_TIMERSLACK");

    Packetizer stream(source, o.pacing);
    std::array<std::int64_t, max_batch> due;
    std::array<std::uint64_t, max_batch> sequence;
    Jitter jitter;
    std::uint64_t packets = 0, heartbeats = 0;
    rusage before{}, after{};
    checked(::getrusage(RUSAGE_SELF, &before), "getrusage");
    const auto start = Clock::now();
    if constexpr (requires { sender.start(start); }) sender.start(start);
    auto heartbeat = start + 1s;
    while (!stream.empty()) {
        unsigned size = 0;
        do {
            const auto packet = stream.next();
            due[size] = packet.due_ns;
            sequence[size] = packet.sequence;
            sender.prepare(size++, packet);
        } while (size < o.batch && !stream.empty());
        unsigned i = 0;
        while (i < size) {
            const auto now = Clock::now();
            if (now >= heartbeat) {
                sender.control(sequence[i], 0);
                ++heartbeats;
                heartbeat = now + 1s;
                continue;
            }
            unsigned end = size;
            if (timed) {
                const auto deadline = start + Nanoseconds(due[i]);
                if (now < deadline) {
                    // A long exchange gap must not delay observing the previous
                    // TX completion until the next dispatch or heartbeat.
                    if constexpr (requires { sender.pending(); }) {
                        if (sender.pending()) continue;
                    }
                    const auto wake = std::min(deadline, heartbeat);
                    if (wake - now > spin_window) std::this_thread::sleep_until(wake - spin_window);
                    continue;
                }
                const auto elapsed = std::chrono::duration_cast<Nanoseconds>(now - start).count();
                end = i + 1;
                while (end < size && due[end] <= elapsed) ++end;
            }
            const unsigned sent = sender.submit(i, end);
            if (!sent || sent > end - i) throw std::runtime_error("invalid transmit progress");
            if (timed) {
                const auto accepted = std::chrono::duration_cast<Nanoseconds>(Clock::now() - start).count();
                for (unsigned j = i; j < i + sent; ++j) jitter.record(accepted - due[j]);
            }
            i += sent;
        }
        packets += size;
    }
    const auto stop = Clock::now();
    const auto duration = std::chrono::duration_cast<Nanoseconds>(stop - start);
    sender.finish_data(stop);
    checked(::getrusage(RUSAGE_SELF, &after), "getrusage");
    for (int retry = 0; retry < 3; ++retry) {
        if (retry) std::this_thread::sleep_for(1ms);
        sender.control(source.messages + 1, mold::end_of_session);
    }
    sender.finish_session();

    const auto micros = [](timeval t) { return t.tv_sec * 1000000LL + t.tv_usec; };
    const auto cpu = micros(after.ru_stime) - micros(before.ru_stime) +
                     micros(after.ru_utime) - micros(before.ru_utime);
    std::cout << "messages " << source.messages << "\ndata_packets " << packets
              << "\nheartbeats " << heartbeats << "\nend_markers 3"
              << "\nsender_cpu_us " << cpu
              << "\nsend_start_ns " << std::chrono::duration_cast<Nanoseconds>(start.time_since_epoch()).count()
              << "\nelapsed_ns " << duration.count()
              << "\nmajor_faults " << after.ru_majflt - before.ru_majflt
              << "\nminor_faults " << after.ru_minflt - before.ru_minflt << '\n';
    const double seconds = std::chrono::duration<double>(duration).count();
    if (seconds > 0) {
        std::cout << std::fixed << "messages_per_second " << static_cast<double>(source.messages) / seconds
                  << "\npackets_per_second " << static_cast<double>(packets) / seconds << '\n';
    }
    if (timed) {
        std::cout << "target_duration_ns " << target << '\n';
        jitter.report(packets);
    }
}

template<class Factory>
void run_sender(const Options& o, Factory make_sender) {
    const File file(o.file);
    if (o.offset >= file.bytes().size()) throw std::runtime_error("--offset outside input file");
    const auto before = Clock::now();
    const auto source = inspect(file.bytes().subspan(o.offset), o.payload, o.limit, o.pacing.mode);
    const auto preparation = std::chrono::duration_cast<Nanoseconds>(Clock::now() - before);
    auto sender = make_sender();
    if (o.wait_start) {
        std::cout << "prepared" << std::endl;
        std::string signal;
        if (!std::getline(std::cin, signal) || std::cin.eof() || signal != "go") {
            throw std::runtime_error("replay cancelled before start");
        }
    }
    if constexpr (requires { sender.refresh_link(o); }) sender.refresh_link(o);
    transmit(sender, o, source);
    if (o.device) {
        std::cout << "tx_device " << o.device << "\nsource_port " << o.source_port << "\nmulticast_loop 0\n";
    }
    std::cout << "input_offset_bytes " << o.offset << "\ninput_bytes " << source.bytes.size()
              << "\ninput_prepare_ns " << preparation.count()
              << "\npacket_plan_bytes " << source.packed.size() * sizeof(Source::Group) << '\n';
}

}  // namespace replay
