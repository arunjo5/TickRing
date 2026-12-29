#include "replay/linux.hpp"

#include <netinet/udp.h>
#include <sys/prctl.h>
#include <sys/resource.h>

#include <array>
#include <chrono>
#include <cstring>
#include <iostream>
#include <thread>

namespace {

using namespace replay;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using WireHeader = std::array<std::byte, mold::header_size>;
constexpr auto spin_window = 250us;

void control(int fd, const mold::Session& session, std::uint64_t next, std::uint16_t count) {
    WireHeader header;
    mold::write_header(header, {session, next, count});
    ssize_t n;
    do {
        n = ::send(fd, header.data(), header.size(), 0);
    } while (n < 0 && errno == EINTR);
    if (n < 0) throw std::system_error(errno, std::generic_category(), "send control");
}

// Each datagram points to its own header and one contiguous slice of the
// source file. The kernel copies those bytes before the send returns.
struct Batch {
    mmsghdr messages[max_batch]{};
    iovec slices[2 * max_batch]{};
    WireHeader headers[max_batch];
    std::int64_t due[max_batch];
    std::uint64_t sequence[max_batch];

    Batch() {
        for (unsigned i = 0; i < max_batch; ++i) {
            slices[2 * i] = {headers[i].data(), headers[i].size()};
            messages[i].msg_hdr.msg_iov = slices + 2 * i;
            messages[i].msg_hdr.msg_iovlen = 2;
        }
    }
    Batch(const Batch&) = delete; // iovecs point into this object.
    Batch& operator=(const Batch&) = delete;

    unsigned prepare(Packetizer& stream, const Options& o) {
        unsigned n = 0;
        while (n < o.batch && !stream.empty()) {
            const auto packet = stream.next();
            mold::write_header(headers[n], {o.session, packet.sequence, packet.count});
            // POSIX iovec has a mutable base even on the send path.
            slices[2 * n + 1] = {const_cast<std::byte*>(packet.blocks.data()), packet.blocks.size()};
            sequence[n] = packet.sequence;
            due[n] = packet.due_ns;
            ++n;
        }
        return n;
    }

    // A UDP_SEGMENT send splits its byte stream at a single fixed stride.
    // Include the complete Mold header in every segment and never extend the
    // prefix past the packets already due. Limit the total IPv4 payload too.
    unsigned equal_prefix(unsigned first, unsigned end) const {
        const auto body = slices[2 * first + 1].iov_len;
        unsigned n = 1;
        while (first + n < end && slices[2 * (first + n) + 1].iov_len == body &&
               (n + 1) * (mold::header_size + body) <= 65507) {
            ++n;
        }
        return n;
    }

    int send_segmented(int fd, unsigned first, unsigned count) {
        const auto stride = static_cast<std::uint16_t>(mold::header_size + slices[2 * first + 1].iov_len);
        alignas(cmsghdr) std::byte control[CMSG_SPACE(sizeof(stride))]{};
        msghdr msg{};
        msg.msg_iov = slices + 2 * first;
        msg.msg_iovlen = 2 * count;
        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);
        auto* option = CMSG_FIRSTHDR(&msg);
        option->cmsg_level = IPPROTO_UDP;
        option->cmsg_type = UDP_SEGMENT;
        option->cmsg_len = CMSG_LEN(sizeof(stride));
        std::memcpy(CMSG_DATA(option), &stride, sizeof(stride));
        const auto bytes = ::sendmsg(fd, &msg, 0);
        if (bytes < 0) return -1;
        if (bytes != stride * count) throw std::runtime_error("short UDP_SEGMENT send");
        return static_cast<int>(count);
    }
};

struct Stats {
    std::uint64_t packets = 0, calls = 0, heartbeats = 0;
    std::uint64_t gso_calls = 0, gso_packets = 0;
    std::uint64_t over_10us = 0, over_100us = 0, over_1ms = 0;
    std::int64_t worst_ns = 0;

    void record(std::int64_t lateness) {
        over_10us += lateness > 10000;
        over_100us += lateness > 100000;
        over_1ms += lateness > 1000000;
        worst_ns = std::max(worst_ns, lateness);
    }
};

void transmit(int fd, const Options& o, const Source& source) {
    const bool timed = o.pacing.mode != Mode::unlimited;
    const auto target = o.pacing.deadline(source.last_ns - source.first_ns, source.messages);
    if (timed) {
        // Limit how much of the spin window Linux can use to coalesce wakeups.
        checked(::prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL), "PR_SET_TIMERSLACK");
    }
    Packetizer stream(source, o.pacing);
    Batch batch;
    Stats stats;
    rusage before{}, after{};
    checked(::getrusage(RUSAGE_SELF, &before), "getrusage");
    const auto start = Clock::now();
    auto heartbeat = start + 1s;
    while (!stream.empty()) {
        const auto size = batch.prepare(stream, o);
        unsigned i = 0;
        while (i < size) {
            const auto now = Clock::now();
            if (now >= heartbeat) {
                control(fd, o.session, batch.sequence[i], 0);
                ++stats.heartbeats;
                heartbeat = now + 1s;
            }
            unsigned end = size;
            if (timed) {
                const auto deadline = start + std::chrono::nanoseconds(batch.due[i]);
                if (now < deadline) {
                    // Sleep through long idle gaps and spin near the deadline.
                    const auto wake = std::min(deadline, heartbeat);
                    if (wake - now > spin_window) std::this_thread::sleep_until(wake - spin_window);
                    continue;
                }
                const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count();
                end = i + 1;
                while (end < size && batch.due[end] <= elapsed) ++end;
            }
            // A partial send commits exactly the reported prefix. Retry the
            // remaining descriptors without advancing sequence numbers twice.
            const auto group = o.gso && end - i >= 4 ? batch.equal_prefix(i, end) : 0u;
            int rc;
            if (group >= 4) {
                rc = batch.send_segmented(fd, i, group);
                ++stats.gso_calls;
                if (rc > 0) stats.gso_packets += group;
            } else {
                rc = ::sendmmsg(fd, batch.messages + i, end - i, 0);
                ++stats.calls;
            }
            if (rc < 0 && errno == EINTR) continue;
            checked(rc, group >= 4 ? "sendmsg UDP_SEGMENT" : "sendmmsg");
            if (!rc) throw std::runtime_error("sendmmsg made no progress");
            const auto sent = static_cast<unsigned>(rc);
            if (timed) {
                const auto accepted = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
                for (unsigned j = i; j < i + sent; ++j) stats.record(accepted - batch.due[j]);
            }
            i += sent;
        }
        stats.packets += size;
    }
    const auto duration = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start);
    checked(::getrusage(RUSAGE_SELF, &after), "getrusage");
    for (int retry = 0; retry < 3; ++retry) {
        if (retry) std::this_thread::sleep_for(1ms);
        control(fd, o.session, source.messages + 1, mold::end_of_session);
    }

    const double seconds = std::chrono::duration<double>(duration).count();
    std::cout << "messages " << source.messages << "\ndata_packets " << stats.packets
              << "\nheartbeats " << stats.heartbeats << "\nend_markers 3"
              << "\nsendmmsg_calls " << stats.calls
              << "\ngso_calls " << stats.gso_calls << "\ngso_packets " << stats.gso_packets
              << "\nsend_start_ns " << std::chrono::duration_cast<std::chrono::nanoseconds>(
                     start.time_since_epoch()).count()
              << "\nelapsed_ns " << duration.count()
              << "\nmajor_faults " << after.ru_majflt - before.ru_majflt
              << "\nminor_faults " << after.ru_minflt - before.ru_minflt;
    if (seconds > 0) {
        std::cout << std::fixed << "\nmessages_per_second " << static_cast<double>(source.messages) / seconds
                  << "\npackets_per_second " << static_cast<double>(stats.packets) / seconds;
    }
    if (timed) {
        std::cout << "\ntarget_duration_ns " << target
                  << "\nsender_late_over_10us " << stats.over_10us
                  << "\nsender_late_over_100us " << stats.over_100us
                  << "\nsender_late_over_1ms " << stats.over_1ms
                  << "\nsender_max_late_ns " << stats.worst_ns;
    }
    std::cout << '\n';
}

}  // namespace

int main(int argc, char** argv) try {
    const auto o = replay::options(argc, argv, true);
    const File file(o.file);
    if (o.offset >= file.bytes().size()) throw std::runtime_error("--offset outside input file");
    const auto before = Clock::now();
    const auto source = inspect(file.bytes().subspan(o.offset), o.payload, o.limit, o.pacing.mode);
    const auto preparation = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - before);
    const Fd fd(checked(::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), "socket"));
    const int dont_fragment = IP_PMTUDISC_DO;
    checked(::setsockopt(fd.value, IPPROTO_IP, IP_MTU_DISCOVER, &dont_fragment,
                         sizeof(dont_fragment)), "IP_MTU_DISCOVER");
    if (o.device) {
        // Keep the flow tuple stable across trials. Suppress local copies
        // when the feed address is multicast.
        o.bind_device(fd.value);
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr = o.interface;
        local.sin_port = htons(o.source_port);
        checked(::bind(fd.value, reinterpret_cast<const sockaddr*>(&local), sizeof(local)), "bind source");
        const int loop = 0;
        checked(::setsockopt(fd.value, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop)), "IP_MULTICAST_LOOP");
    }
    if (o.multicast()) {
        checked(::setsockopt(fd.value, IPPROTO_IP, IP_MULTICAST_IF, &o.interface,
                             sizeof(o.interface)), "IP_MULTICAST_IF");
    }
    checked(::connect(fd.value, reinterpret_cast<const sockaddr*>(&o.endpoint),
                      sizeof(o.endpoint)), "connect");
    // Let the coordinator start RX only after inspection and packet planning.
    // A closed control pipe cancels the run without sending a single packet.
    if (o.wait_start) {
        std::cout << "prepared" << std::endl;
        std::string signal;
        if (!std::getline(std::cin, signal) || std::cin.eof() || signal != "go") {
            throw std::runtime_error("replay cancelled before start");
        }
    }
    transmit(fd.value, o, source);
    if (o.device) {
        std::cout << "tx_device " << o.device << "\nsource_port " << o.source_port << "\nmulticast_loop 0\n";
    }
    std::cout << "input_offset_bytes " << o.offset << "\ninput_bytes " << source.bytes.size()
              << "\ninput_prepare_ns " << preparation.count()
              << "\npacket_plan_bytes " << source.packed.size() * sizeof(Source::Group) << '\n';
} catch (const std::exception& error) {
    std::cerr << "itch-replay: " << error.what() << '\n';
    return 1;
}
