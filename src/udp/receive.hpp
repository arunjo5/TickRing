#pragma once

#include "../replay/receiver.hpp"
#include "options.hpp"
#include "../receive/report.hpp"

#include <linux/errqueue.h>
#include <linux/net_tstamp.h>
#include <sys/resource.h>

#include <chrono>
#include <type_traits>

namespace udp {
using replay::checked;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct Stats : BatchStats {
    std::uint64_t truncated = 0, control_truncated = 0;
    std::uint64_t socket_drops = 0;
    std::uint32_t last_drops = 0;
};

// Keep the iovecs, control buffers and packet storage at stable addresses.
// The control length is an in/out parameter. Reset it on every slot reuse.
struct Batch {
    struct Slot {
        alignas(64) std::byte packet[replay::mtu_payload];
        alignas(cmsghdr) std::byte control[CMSG_SPACE(sizeof(scm_timestamping64)) +
                                           CMSG_SPACE(sizeof(std::uint32_t))];
        iovec slice{packet, sizeof(packet)};
    };
    Slot slots[replay::max_batch]{};
    mmsghdr entries[replay::max_batch]{};

    Batch() {
        for (unsigned i = 0; i < replay::max_batch; ++i) {
            auto& hdr = entries[i].msg_hdr;
            hdr.msg_iov = &slots[i].slice;
            hdr.msg_iovlen = 1;
            hdr.msg_control = slots[i].control;
            hdr.msg_controllen = sizeof(slots[i].control);
        }
    }
    Batch(const Batch&) = delete;
    Batch& operator=(const Batch&) = delete;

    template<class Sink>
    void dispatch(unsigned index, feed::Handler& handler, Stats& stats, Sink& sink) {
        auto& entry = entries[index];
        auto& hdr = entry.msg_hdr;
        if (hdr.msg_flags & MSG_CTRUNC) ++stats.control_truncated;
        if constexpr (std::is_same_v<Sink, Latency>) sink.arrival_ns = 0;
        for (auto* c = CMSG_FIRSTHDR(&hdr); c; c = CMSG_NXTHDR(&hdr, c)) {
            if (c->cmsg_level != SOL_SOCKET) continue;
            if (c->cmsg_type == SO_RXQ_OVFL && c->cmsg_len == CMSG_LEN(sizeof(std::uint32_t))) {
                std::uint32_t drops;
                std::memcpy(&drops, CMSG_DATA(c), sizeof(drops));
                stats.socket_drops += static_cast<std::uint32_t>(drops - stats.last_drops);
                stats.last_drops = drops;
            }
            if constexpr (std::is_same_v<Sink, Latency>) {
                if (c->cmsg_type == SO_TIMESTAMPING_NEW &&
                    c->cmsg_len == CMSG_LEN(sizeof(scm_timestamping64))) {
                    scm_timestamping64 value;
                    std::memcpy(&value, CMSG_DATA(c), sizeof(value));
                    const auto& sw = value.ts[0];
                    sink.arrival_ns = static_cast<std::uint64_t>(sw.tv_sec) * 1000000000 +
                                      static_cast<std::uint64_t>(sw.tv_nsec);
                }
            }
        }
        hdr.msg_controllen = sizeof(slots[index].control);
        if (hdr.msg_flags & MSG_TRUNC) {
            ++stats.truncated;
            return;
        }
        handler.packet({slots[index].packet, entry.msg_len}, sink);
    }
};

template<class Sink, class Check>
bool run(const Options& o, Sink& sink, Check check, int ifindex = 0) {
    const replay::Fd fd(checked(::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), "socket"));
    const int enabled = 1;
    checked(::setsockopt(fd.value, SOL_SOCKET, SO_RXQ_OVFL, &enabled, sizeof(enabled)), "SO_RXQ_OVFL");
    if constexpr (std::is_same_v<Sink, Latency>) {
        const int flags = SOF_TIMESTAMPING_RX_SOFTWARE | SOF_TIMESTAMPING_SOFTWARE;
        checked(::setsockopt(fd.value, SOL_SOCKET, SO_TIMESTAMPING_NEW, &flags, sizeof(flags)),
                "SO_TIMESTAMPING_NEW");
    }

    feed::Handler handler(o.session, o.expected);
    const auto& seq = handler.sequence();
    Stats stats;
    Batch batch;
    const int flags = o.spin ? MSG_DONTWAIT : MSG_WAITFORONE;
    const auto timeout = std::chrono::milliseconds(o.timeout_ms);
    Clock::time_point decoded{};
    rusage before{}, after{};
    checked(::getrusage(RUSAGE_SELF, &before), "getrusage");
    replay::listen_on(fd.value, o, o.timeout_ms, o.rcvbuf, ifindex);
    auto expiry = Clock::now() + timeout;
    bool draining = false;
    for (;;) {
        // Never wait for a batch to fill. SO_RCVTIMEO bounds the first
        // blocking receive. recvmmsg's own timeout can hang on a short batch.
        const int count = ::recvmmsg(fd.value, batch.entries, o.batch, flags, nullptr);
        if (count < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                throw std::system_error(errno, std::generic_category(), "recvmmsg");
            }
            if (!o.spin || Clock::now() >= expiry) break;
            ++stats.empty_polls;
            continue;
        }
        ++stats.batches;
        stats.largest_batch = std::max(stats.largest_batch, static_cast<unsigned>(count));
        for (int i = 0; i < count; ++i) {
            batch.dispatch(static_cast<unsigned>(i), handler, stats, sink);
        }
        const auto now = Clock::now();
        // Share the sender's monotonic epoch in the namespace harness. Stop
        // at the batch containing the final message, before the EOS drain.
        if (handler.messages == o.expected && decoded == Clock::time_point{}) decoded = now;
        if (!draining && seq.ended()) {
            draining = true;
            expiry = now + 20ms;
            if (!o.spin) replay::set_timeout(fd.value, 20);
        } else if (now >= expiry) {
            break;
        } else if (!draining) {
            expiry = now + timeout;
        }
    }

    checked(::getrusage(RUSAGE_SELF, &after), "getrusage");
    std::cout << "socket_drops " << stats.socket_drops << "\ntruncated " << stats.truncated
              << "\ncontrol_truncated " << stats.control_truncated << '\n';
    const bool ok = check(handler) && !stats.truncated && !stats.control_truncated && !stats.socket_drops;
    return report(o, handler, sink, stats, ok, decoded, before, after);
}

}  // namespace udp
