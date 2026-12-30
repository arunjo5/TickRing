#include "xdp/socket.hpp"
#include "xdp/checksum.hpp"
#include "udp/receive.hpp"
#include "receive/ingress.hpp"

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// Subscribe to multicast at the link even though the data goes directly to
// the XSK. No UDP socket is bound to the feed port on this path.
replay::Fd subscribe(const xdp::Options& o) {
    if (!o.multicast()) return replay::Fd(-1);
    const int fd = replay::checked(::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), "membership socket");
    const ip_mreqn request{o.endpoint.sin_addr, o.interface, static_cast<int>(o.index)};
    if (::setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &request, sizeof(request)) < 0) {
        const int error = errno;
        ::close(fd);
        throw std::system_error(error, std::generic_category(), "IP_ADD_MEMBERSHIP");
    }
    return replay::Fd(fd);
}

class Ingress : public feed::Ingress {
    xdp::Stamps stamps_;

public:
    Ingress(unsigned rate, const xdp::Program& program) : feed::Ingress(rate), stamps_(program) {}
    void begin_packet(std::uint64_t seq) { begin(seq, stamps_.take(seq)); }
};

bool pass(const xdp::Options& o, const xdp::Program& program, auto& sink) {
    const auto link = program.attach(o);
    const auto audit = [&](const auto& handler) { return program.finish(link, o, handler); };
    return udp::run(o, sink, audit, static_cast<int>(o.index));
}

bool receive(const xdp::Options& o, const xdp::Program& program, auto& sink) {
    xdp::Socket socket(o);
    const auto membership = subscribe(o);
    feed::Handler handler(o.session, o.expected);
    const auto target = o.target();
    const auto timeout = std::chrono::milliseconds(o.timeout_ms);
    std::uint64_t invalid_frames = 0, checksum_errors = 0, wakeups = 0;
    udp::BatchStats stats;
    bool draining = false;
    rusage before{}, after{};
    const auto link = program.attach(o, socket.fd());
    replay::checked(::getrusage(RUSAGE_SELF, &before), "getrusage");
    std::cout << "ready " << ntohs(o.endpoint.sin_port) << "\nbind_mode "
              << (o.zero_copy ? "zero-copy" : "copy") << "\nring_size " << o.ring
              << "\nrx_wakeup " << (o.implicit_wakeup ? "implicit" : "explicit")
              << "\nrx_device " << o.device << std::endl;
    auto expiry = Clock::now() + timeout;
    for (;;) {
        const auto n = socket.receive(o.batch, [&](feed::Bytes frame) {
            const auto* p = reinterpret_cast<const unsigned char*>(frame.data());
            feed_slice slice;
            if (!feed_datagram(p, p + frame.size(), &target, &slice) || slice.length > replay::mtu_payload) {
                ++invalid_frames;
            } else if (!xdp::valid_checksums(frame, slice)) {
                ++checksum_errors;
            } else {
                handler.packet(frame.subspan(slice.offset, slice.length), sink);
            }
        });
        const auto now = Clock::now();
        // A starved zero-copy driver may need a kick as soon as FILL
        // entries are returned, even with more RX descriptors pending.
        if (n && o.zero_copy && socket.needs_wakeup()) {
            socket.wait(0);
            ++wakeups;
        }
        if (!n) {
            if (now >= expiry) break;
            ++stats.empty_polls;
            if (!o.spin) {
                socket.wait(static_cast<int>(std::chrono::ceil<std::chrono::milliseconds>(expiry - now).count()));
            } else if (socket.needs_wakeup()) {
                socket.wait(0);
                ++wakeups;
            }
            continue;
        }
        ++stats.batches;
        stats.largest_batch = std::max(stats.largest_batch, n);
        stats.decoded(now, handler.messages, o.expected);
        if (!draining && handler.sequence().ended()) {
            draining = true;
            expiry = now + 20ms;
        } else if (now >= expiry) {
            break;
        } else if (!draining) {
            expiry = now + timeout;
        }
    }
    replay::checked(::getrusage(RUSAGE_SELF, &after), "getrusage");
    const bool filter_ok = program.finish(link, o, handler);
    std::cout << "invalid_frames " << invalid_frames << "\nchecksum_errors " << checksum_errors
              << "\nneed_wakeups " << wakeups << '\n';
    const bool ring_ok = socket.report();
    return udp::report(o, handler, sink, stats, ring_ok && filter_ok && !invalid_frames && !checksum_errors,
                       before, after);
}

}  // namespace

int main(int argc, char** argv) try {
    const auto o = xdp::options(argc, argv);
    const xdp::Program program(o);
    if (o.ingress) {
        Ingress sink(o.ingress_rate, program);
        return pass(o, program, sink) ? 0 : 1;
    }
    if (o.latency) {
        xdp::Latency sink(o.expected, program);
        if (o.pass) return pass(o, program, sink) ? 0 : 1;
        return receive(o, program, sink) ? 0 : 1;
    }
    if (o.verify) {
        const replay::File file(o.verify);
        udp::Verify sink(file.bytes(), o.expected);
        return receive(o, program, sink) ? 0 : 1;
    }
    udp::Throughput sink;
    return receive(o, program, sink) ? 0 : 1;
} catch (const std::exception& error) {
    std::cerr << "xdp-recv: " << error.what() << '\n';
    return 1;
}
