#pragma once

#include "../udp/options.hpp"
#include "abi.h"

#include <linux/if_link.h>
#include <net/if.h>

#include <bit>
#include <vector>

namespace xdp {

struct Options : udp::Options {
    unsigned index = 0;
    unsigned queue = 0;
    unsigned ring = 16384;
    bool native = true;
    bool zero_copy = false;
    bool implicit_wakeup = false;
    bool pass = false;
    bool ingress = false;
    unsigned ingress_rate = 0;

    [[nodiscard]] unsigned mode() const { return native ? XDP_FLAGS_DRV_MODE : XDP_FLAGS_SKB_MODE; }
    [[nodiscard]] feed_endpoint target() const { return {endpoint.sin_addr.s_addr, endpoint.sin_port}; }
};

inline Options options(int argc, char** argv) {
    if (argc < 6) {
        throw std::runtime_error("usage: xdp-recv DEVICE IPV4 PORT --expect N [--queue N] "
            "[--xdp-mode native|generic] [--bind copy|zero-copy] [--ring-size N] [--implicit-wakeup] "
            "[--interface LOCAL_IPV4] [--session TEN_CHARS] [--timeout-ms N] "
            "[--batch 1..64] [--wait spin|block] [--verify FILE | --latency [--udp] | --udp --arrival-bins exchange|RATE]");
    }
    Options o;
    std::vector<char*> common{argv[0], argv[2], argv[3]};
    bool socket_buffer = false, xsk_flags = false;
    for (int i = 4; i < argc; ++i) {
        const std::string_view key = argv[i];
        if (key == "--device") {
            throw std::runtime_error("xdp-recv takes DEVICE as its first argument");
        } else if (key == "--udp") {
            o.pass = true;
        } else if (key == "--implicit-wakeup") {
            o.implicit_wakeup = true;
            xsk_flags = true;
        } else if (key == "--latency") {
            common.push_back(argv[i]);
        } else {
            if (++i == argc) throw std::runtime_error("missing value for " + std::string(key));
            const std::string_view value = argv[i];
            if (key == "--arrival-bins" && !o.ingress) {
                o.ingress = true;
                if (value != "exchange") o.ingress_rate = replay::number<unsigned>(value, 1, 1000000000);
            } else if (key == "--queue") {
                o.queue = replay::number<unsigned>(value, 0, 65535);
            } else if (key == "--xdp-mode") {
                if (value != "native" && value != "generic") throw std::runtime_error("invalid XDP mode");
                o.native = value == "native";
            } else if (key == "--bind") {
                if (value != "copy" && value != "zero-copy") throw std::runtime_error("invalid XSK bind mode");
                o.zero_copy = value == "zero-copy";
                xsk_flags = true;
            } else if (key == "--ring-size") {
                o.ring = replay::number<unsigned>(value, 64, 32768);
                if (!std::has_single_bit(o.ring)) throw std::runtime_error("ring size must be a power of two");
                xsk_flags = true;
            } else {
                if (key == "--rcvbuf") socket_buffer = true;
                common.push_back(argv[i - 1]);
                common.push_back(argv[i]);
            }
        }
    }
    static_cast<udp::Options&>(o) = udp::options(static_cast<int>(common.size()), common.data());
    o.device = argv[1];
    if (o.endpoint.sin_port == 0) throw std::runtime_error("provide a nonzero feed port");
    if (o.ingress) {
        if (!o.pass || o.latency || o.verify) throw std::runtime_error("run --arrival-bins separately with --udp");
        o.latency = true;  // Request XDP entry stamps only. No decode latency is scored.
    }
    if (o.pass && (!o.latency || xsk_flags)) throw std::runtime_error("--udp requires timing without XSK options");
    if (!o.pass && socket_buffer) throw std::runtime_error("--rcvbuf applies to UDP sockets only");
    if (!o.native && o.zero_copy) throw std::runtime_error("zero-copy requires native XDP");
    if (o.implicit_wakeup && !o.zero_copy) throw std::runtime_error("--implicit-wakeup requires zero-copy RX");
    o.index = if_nametoindex(o.device);
    if (!o.index) throw std::system_error(errno, std::generic_category(), o.device);
    // Existing multicast callers can still join by ifindex alone.
    if (!o.multicast() || o.interface.s_addr != INADDR_ANY) o.check_device(false);
    return o;
}

}  // namespace xdp
