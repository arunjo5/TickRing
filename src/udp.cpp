#include "udp/receive.hpp"

int main(int argc, char** argv) try {
    const auto o = udp::options(argc, argv);
    const auto run = [&](auto& sink) {
        return udp::run(o, sink, [](const auto&) { return true; });
    };
    if (o.verify) {
        const replay::File file(o.verify);
        const auto source = replay::inspect(file.bytes(), replay::mtu_payload, o.expected);
        udp::Verify sink{source.bytes};
        return run(sink) ? 0 : 1;
    }
    if (o.latency) {
        udp::Latency sink(o.expected);
        return run(sink) ? 0 : 1;
    }
    udp::Throughput sink;
    return run(sink) ? 0 : 1;
} catch (const std::exception& error) {
    std::cerr << "udp-recv: " << error.what() << '\n';
    return 1;
}
