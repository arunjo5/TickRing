#pragma once

#include "../replay/linux.hpp"

namespace udp {

struct Options : replay::Endpoint {
    std::uint64_t expected = 0;
    unsigned batch = 8;
    int timeout_ms = 30000;
    int rcvbuf = 16 * 1024 * 1024;
    bool spin = true;
    bool latency = false;
    const char* verify = nullptr;
};

inline Options options(int argc, char** argv) {
    using replay::number;
    if (argc < 5) {
        throw std::runtime_error(
            "usage: udp-recv IPV4 PORT --expect MESSAGES [--interface LOCAL_IPV4] [--device IFNAME] "
            "[--session TEN_CHARS] [--timeout-ms MS] [--batch 1..64] [--wait spin|block] "
            "[--rcvbuf BYTES] [--latency | --verify FILE]");
    }
    Options o;
    o.endpoint.sin_family = AF_INET;
    o.endpoint.sin_addr = replay::ipv4(argv[1]);
    o.endpoint.sin_port = htons(number<std::uint16_t>(argv[2], 0, 65535));
    for (int i = 3; i < argc; ++i) {
        const std::string_view key = argv[i];
        if (key == "--latency") {
            o.latency = true;
            continue;
        }
        if (++i == argc) throw std::runtime_error("missing value for " + std::string(key));
        const std::string_view arg = argv[i];
        if (key == "--expect") o.expected = number<std::uint64_t>(arg, 1, UINT64_MAX - 1);
        else if (key == "--interface" && o.multicast()) o.interface = replay::ipv4(argv[i]);
        else if (key == "--device" && !o.device) o.device = argv[i];
        else if (key == "--session") o.set_session(arg);
        else if (key == "--timeout-ms") o.timeout_ms = number<int>(arg, 1, INT32_MAX);
        else if (key == "--batch") o.batch = number<unsigned>(arg, 1, replay::max_batch);
        else if (key == "--rcvbuf") o.rcvbuf = number<int>(arg, 1, INT32_MAX);
        else if (key == "--verify") o.verify = argv[i];
        else if (key == "--wait" && (arg == "spin" || arg == "block")) o.spin = arg == "spin";
        else throw std::runtime_error("invalid receiver option: " + std::string(key));
    }
    if (!o.expected) throw std::runtime_error("--expect is required for tail loss detection");
    if (o.latency && o.verify) throw std::runtime_error("run --latency and --verify separately");
    o.check_device(false);
    return o;
}

}  // namespace udp
