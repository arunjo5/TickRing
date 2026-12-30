#include "receive/ingress.hpp"
#include "itch/messages.hpp"

#include <cstdlib>
#include <sstream>

namespace {

void check(bool ok) {
    if (!ok) std::abort();
}

void tick(feed::Ingress& bins, std::uint64_t sequence, std::uint64_t ns) {
    itch::SystemEvent message{};
    message.header.timestamp_ns = ns;
    bins(message, nullptr, sequence);
}

std::string finish(feed::Ingress& bins, bool clean = true) {
    std::ostringstream output;
    auto* saved = std::cout.rdbuf(output.rdbuf());
    bins.report(clean);
    std::cout.rdbuf(saved);
    return output.str();
}

}  // namespace

int main() {
    // Exchange-time packets may group multiple messages sharing a timestamp.
    feed::Ingress exchange(0);
    exchange.begin(1, 50);
    tick(exchange, 1, 900);
    tick(exchange, 2, 900);
    exchange.begin(3, 1000049);
    tick(exchange, 3, 1000900);
    exchange.begin(4, 3000050);
    tick(exchange, 4, 1000901);
    check(finish(exchange).ends_with("ingress_samples 3\ningress_errors 0\n"
           "ingress_bin_ms 0 1 2\ningress_bin_ms 1 2 0\ningress_bin_ms 3 0 1\n"));
    check(exchange.complete());

    // A packed packet is due at the last message. The second and third
    // packets therefore belong at 1 and 1.5 ms relative to the first.
    feed::Ingress packed(2000);
    packed.begin(1, 800);
    tick(packed, 1, 50);
    packed.begin(2, 1000800);
    tick(packed, 2, 60);
    tick(packed, 3, 90);
    packed.begin(4, 1500800);
    tick(packed, 4, 99);
    check(finish(packed).ends_with("ingress_bin_ms 0 1 1\ningress_bin_ms 1 2 2\n"));
    check(packed.complete());

    for (int fault = 0; fault < 6; ++fault) {
        feed::Ingress invalid(0);
        invalid.begin(1, 100);
        tick(invalid, 1, 100);
        if (fault != 0) invalid.begin(fault == 1 ? 3 : 2, fault == 2 ? 0 :
                                      fault == 3 ? 99 : fault == 4 ? 120000000100ULL : 200);
        tick(invalid, 2, fault == 5 ? 99 : 101);
        check(finish(invalid).find("ingress_bin_ms") == std::string::npos);
        check(!invalid.complete());
    }
    feed::Ingress loss(0);
    loss.begin(1, 100);
    tick(loss, 1, 300);
    check(finish(loss, false).find("ingress_bin_ms") == std::string::npos);
}
