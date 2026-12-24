#include "replay/receiver.hpp"
#include "udp/options.hpp"
#include "udp/sinks.hpp"

#include <linux/errqueue.h>
#include <linux/net_tstamp.h>
#include <sys/resource.h>

#include <chrono>
#include <type_traits>

namespace {

using namespace udp;
using replay::checked;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct Stats {
    std::uint64_t batches = 0, empty_polls = 0, truncated = 0, control_truncated = 0;
    std::uint64_t socket_drops = 0;
    std::uint32_t last_drops = 0;
    unsigned largest_batch = 0;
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

template<class Sink>
bool run(const Options& o, Sink& sink) {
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
    replay::listen_on(fd.value, o, o.timeout_ms, o.rcvbuf);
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
    const auto micros = [](timeval t) { return t.tv_sec * 1000000LL + t.tv_usec; };
    const auto cpu = micros(after.ru_stime) - micros(before.ru_stime) +
                     micros(after.ru_utime) - micros(before.ru_utime);
    bool ok = handler.clean() && !stats.truncated && !stats.control_truncated && !stats.socket_drops;
    std::cout << "wait " << (o.spin ? "spin" : "block") << "\nbatch " << o.batch
              << "\nreceiver_cpu_us " << cpu
              << "\nreceiver_major_faults " << after.ru_majflt - before.ru_majflt
              << "\nreceiver_minor_faults " << after.ru_minflt - before.ru_minflt
              << "\nbatches " << stats.batches << "\nlargest_batch " << stats.largest_batch
              << "\nempty_polls " << stats.empty_polls << "\nsocket_drops " << stats.socket_drops
              << "\ntruncated " << stats.truncated << "\ncontrol_truncated " << stats.control_truncated
              << "\nmessages " << handler.messages << "\ndata_packets " << handler.data_packets
              << "\nheartbeats " << handler.heartbeats << "\nend_markers " << handler.end_markers
              << "\ngaps " << seq.gaps() << "\nmissing " << handler.missing()
              << "\nlate " << seq.late() << "\nduplicates " << seq.duplicates()
              << "\nmalformed " << handler.malformed << "\nerrors " << seq.errors()
              << "\nend_of_session " << seq.ended() << '\n';
    for (std::size_t i = 0; i < handler.by_type.size(); ++i) {
        if (handler.by_type[i]) std::cout << "type_" << static_cast<char>(i) << ' ' << handler.by_type[i] << '\n';
    }
    if constexpr (std::is_same_v<Sink, Verify>) {
        std::cout << "matched_prefix_bytes " << sink.matched << '\n';
        ok = ok && !sink.failed && sink.remaining.empty();
    }
    if constexpr (std::is_same_v<Sink, Latency>) {
        sink.report(ok);
        ok = ok && sink.complete();
    }
    if (ok) {
        std::cout << "last_decode_batch_ns " << std::chrono::duration_cast<std::chrono::nanoseconds>(
            decoded.time_since_epoch()).count() << '\n';
    }
    if (!seq.ended()) std::cerr << "timed out before end of session\n";
    if (!ok) std::cerr << "udp-recv: incomplete or invalid feed, see counters\n";
    return ok;
}

}  // namespace

int main(int argc, char** argv) try {
    const auto o = udp::options(argc, argv);
    if (o.verify) {
        const replay::File file(o.verify);
        const auto source = replay::inspect(file.bytes(), replay::mtu_payload, o.expected);
        udp::Verify sink{source.bytes};
        return run(o, sink) ? 0 : 1;
    }
    if (o.latency) {
        udp::Latency sink(o.expected);
        return run(o, sink) ? 0 : 1;
    }
    udp::Throughput sink;
    return run(o, sink) ? 0 : 1;
} catch (const std::exception& error) {
    std::cerr << "udp-recv: " << error.what() << '\n';
    return 1;
}
