#include "mold/sequence.hpp"
#include "replay/linux.hpp"

#include <array>
#include <chrono>
#include <cstring>
#include <iostream>

namespace {

using namespace replay;

void set_timeout(int fd, int ms) {
    const timeval timeout{ms / 1000, (ms % 1000) * 1000};
    checked(::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)), "SO_RCVTIMEO");
}

void listen_on(int fd, const Options& o) {
    const int buffer = 16 * 1024 * 1024;
    // In the isolated network test we have CAP_NET_ADMIN. Enlarge just this
    // socket. An unprivileged check respects the kernel's ordinary buffer cap.
    if (::setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &buffer, sizeof(buffer)) < 0) {
        checked(::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer)), "SO_RCVBUF");
    }
    auto endpoint = o.endpoint;
    checked(::bind(fd, reinterpret_cast<sockaddr*>(&endpoint), sizeof(endpoint)), "bind");
    if (o.multicast()) {
        const ip_mreq membership{o.endpoint.sin_addr, o.interface};
        checked(::setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &membership,
                             sizeof(membership)), "IP_ADD_MEMBERSHIP");
    }
    set_timeout(fd, o.timeout_ms);
    int actual = 0;
    socklen_t size = sizeof(actual);
    checked(::getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &actual, &size), "SO_RCVBUF");
    size = sizeof(endpoint);
    checked(::getsockname(fd, reinterpret_cast<sockaddr*>(&endpoint), &size), "getsockname");
    std::cout << "ready " << ntohs(endpoint.sin_port) << "\nreceive_buffer " << actual << std::endl;
}

// Correctness probe only. The reference file is already validated. A clean
// session must reproduce its length prefixes and payloads in order, exactly.
bool verify(int fd, const Options& o, Source source) {
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;
    mold::SequenceTracker tracker(o.session);
    std::uint64_t packets = 0, messages = 0, malformed = 0, heartbeats = 0, end_markers = 0;
    std::size_t matched = 0;
    bool failed = false;
    auto fail = [&](const char* reason, std::uint64_t expected, std::uint64_t got) {
        if (!failed) {
            std::cerr << reason << ", expected sequence " << expected << ", got " << got << '\n';
        }
        failed = true;
    };

    std::array<std::byte, 65535> data;
    auto expiry = Clock::now() + std::chrono::milliseconds(o.timeout_ms);
    for (;;) {
        const ssize_t length = ::recv(fd, data.data(), data.size(), 0);
        if (length < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            throw std::system_error(errno, std::generic_category(), "recv");
        }
        const auto now = Clock::now();
        if (now >= expiry) break;
        const Bytes packet{data.data(), static_cast<std::size_t>(length)};
        const auto header = mold::parse(packet);
        if (!header) {
            if (!failed) std::cerr << "malformed MoldUDP64 datagram\n";
            ++malformed;
            failed = true;
            continue;
        }
        const auto expected = tracker.next();
        const auto ended = tracker.ended();
        const auto final_seq = source.messages + 1;
        const auto count = header->count == mold::end_of_session ? 0u : header->count;
        if (header->sequence > final_seq || count > final_seq - header->sequence) {
            fail("sequence outside source", expected, header->sequence);
            ++malformed;
            continue;
        }
        const auto seen = tracker.observe(*header);
        if (seen != mold::Observation::in_order) {
            fail(seen == mold::Observation::wrong_session ? "unexpected session" : "sequence error",
                 expected, header->sequence);
        }
        if (seen == mold::Observation::wrong_session || seen == mold::Observation::invalid) continue;
        if (header->count == mold::end_of_session) {
            ++end_markers;
            // Drain repeated end markers and any delayed data for a short grace period.
            if (!ended) {
                set_timeout(fd, 20);
                expiry = now + 20ms;
            }
            if (header->sequence != source.messages + 1) {
                fail("incorrect end of session", source.messages + 1, header->sequence);
            }
            continue;
        }
        if (!ended) expiry = now + std::chrono::milliseconds(o.timeout_ms);
        if (header->count == 0) {
            ++heartbeats;
        } else {
            ++packets;
            messages += header->count;
            // After a discontinuity, keep accounting for sequence numbers.
            // The prefix byte offset is no longer valid for comparing content.
            if (failed) continue;
            const auto body = packet.subspan(mold::header_size);
            if (body.size() > source.bytes.size() - matched ||
                std::memcmp(source.bytes.data() + matched, body.data(), body.size()) != 0) {
                std::cerr << "reference mismatch in packet starting at sequence "
                          << header->sequence << '\n';
                failed = true;
                continue;
            }
            matched += body.size();
        }
    }

    if (!tracker.ended()) std::cerr << "timed out before end of session\n";
    // The reference tells us about tail loss even if every EOS was dropped.
    const auto tail = source.messages + 1 > tracker.next() ? source.messages + 1 - tracker.next() : 0;
    std::cout << "messages " << messages << "\ndata_packets " << packets
              << "\nmatched_prefix_bytes " << matched << "\nheartbeats " << heartbeats
              << "\nend_markers " << end_markers
              << "\ngaps " << tracker.gaps() << "\nmissing " << tracker.missing() + tail
              << "\nlate " << tracker.late() << "\nduplicates " << tracker.duplicates()
              << "\nmalformed " << malformed << "\nerrors " << tracker.errors()
              << "\nend_of_session " << tracker.ended() << '\n';
    return !failed && tracker.clean() && messages == source.messages && matched == source.bytes.size();
}

}  // namespace

int main(int argc, char** argv) try {
    const auto o = replay::options(argc, argv, false);
    const File file(o.file);
    const auto source = inspect(file.bytes(), mtu_payload, o.limit);
    const Fd fd(checked(::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), "socket"));
    listen_on(fd.value, o);
    return verify(fd.value, o, source) ? 0 : 1;
} catch (const std::exception& error) {
    std::cerr << "mold-check: " << error.what() << '\n';
    return 1;
}
