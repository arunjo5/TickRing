#include "replay/dispatch.hpp"

#include <netinet/udp.h>

namespace {

using namespace replay;
using WireHeader = std::array<std::byte, mold::header_size>;

// Each datagram points to its own header and a contiguous slice of the
// source file. The kernel copies those bytes before the send returns.
struct UdpSender {
    const Options& o;
    Fd fd{checked(::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), "socket")};
    mmsghdr messages[max_batch]{};
    iovec slices[2 * max_batch]{};
    WireHeader headers[max_batch];
    std::uint64_t calls = 0, gso_calls = 0, gso_packets = 0;

    explicit UdpSender(const Options& options) : o(options) {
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
        for (unsigned i = 0; i < max_batch; ++i) {
            slices[2 * i] = {headers[i].data(), headers[i].size()};
            messages[i].msg_hdr.msg_iov = slices + 2 * i;
            messages[i].msg_hdr.msg_iovlen = 2;
        }
    }

    void control(std::uint64_t next, std::uint16_t count) {
        WireHeader header;
        mold::write_header(header, {o.session, next, count});
        ssize_t n;
        do {
            n = ::send(fd.value, header.data(), header.size(), 0);
        } while (n < 0 && errno == EINTR);
        if (n < 0) throw std::system_error(errno, std::generic_category(), "send control");
        if (n != static_cast<ssize_t>(header.size())) throw std::runtime_error("short UDP control");
    }

    void prepare(unsigned i, const Packet& packet) {
        mold::write_header(headers[i], {o.session, packet.sequence, packet.count});
        slices[2 * i + 1] = {const_cast<std::byte*>(packet.blocks.data()), packet.blocks.size()};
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

    int send_segmented(unsigned first, unsigned count) {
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
        const auto bytes = ::sendmsg(fd.value, &msg, 0);
        if (bytes < 0) return -1;
        if (bytes != stride * count) throw std::runtime_error("short UDP_SEGMENT send");
        return static_cast<int>(count);
    }

    unsigned submit(unsigned i, unsigned end) {
        const auto group = o.gso && end - i >= 4 ? equal_prefix(i, end) : 0u;
        int rc;
        do {
            if (group >= 4) {
                rc = send_segmented(i, group);
                ++gso_calls;
                if (rc > 0) gso_packets += group;
            } else {
                rc = ::sendmmsg(fd.value, messages + i, end - i, 0);
                ++calls;
            }
        } while (rc < 0 && errno == EINTR);
        return static_cast<unsigned>(checked(rc, group >= 4 ? "sendmsg UDP_SEGMENT" : "sendmmsg"));
    }

    void finish_data(Clock::time_point) const {}

    void finish_session() const {
        std::cout << "sendmmsg_calls " << calls << "\ngso_calls " << gso_calls
                  << "\ngso_packets " << gso_packets << '\n';
    }
};

}  // namespace

int main(int argc, char** argv) try {
    const auto o = replay::options(argc, argv, true);
    replay::run_sender(o, [&] { return UdpSender(o); });
} catch (const std::exception& error) {
    std::cerr << "itch-replay: " << error.what() << '\n';
    return 1;
}
