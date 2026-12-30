#include "replay/dispatch.hpp"

#include <cstdlib>
#include <source_location>
#include <sstream>

namespace {

void check(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) {
        std::cerr << where.file_name() << ':' << where.line() << ": dispatch check failed\n";
        std::exit(EXIT_FAILURE);
    }
}

void rejects(auto run) {
    try {
        run();
    } catch (const std::runtime_error&) {
        return;
    }
    check(false);
}

void jitter() {
    replay::Jitter bins;
    rejects([&] { bins.record(-1); });
    for (int ns : {0, 127, 128, 256}) bins.record(ns);
    bins.record(INT64_MAX);
    check(bins.upper(200) == 0 && bins.upper(400) == 127);
    check(bins.upper(500) == 129 && bins.upper(800) == 259 && bins.upper(999) == INT64_MAX);

    replay::Jitter thresholds;
    for (int ns : {10000, 10001, 100000, 100001, 1000000, 1000001}) thresholds.record(ns);
    rejects([&] { thresholds.report(5); });
    std::ostringstream output;
    auto* saved = std::cout.rdbuf(output.rdbuf());
    thresholds.report(6);
    std::cout.rdbuf(saved);
    check(output.str().starts_with("sender_late_over_10us 5\nsender_late_over_100us 3\n"
                                   "sender_late_over_1ms 1\nsender_max_late_ns 1000001\n"));
    check(thresholds.upper(999) == 1000001);  // Clamp the last bin to the actual maximum.
}

// Single-message packets, two due immediately and two due after 1 ms.
constexpr char input[] =
    "\x00\x0cS\0\0\0\0\0\0\0\0\0\0O"
    "\x00\x0cS\0\0\0\0\0\0\0\0\0\0S"
    "\x00\x0cS\0\0\0\0\0\0\0\x0f\x42\x40Q"
    "\x00\x0cS\0\0\0\0\0\0\0\x0f\x42\x40M";

struct Sender {
    unsigned progress = 1;
    replay::Clock::time_point before = replay::Clock::now();
    unsigned prepared = 0, sent = 0, eos = 0;
    bool drained = false, finished = false;

    void prepare(unsigned i, const replay::Packet& p) {
        check(i == prepared % 3 && p.count == 1 && p.sequence == prepared + 1);
        check(p.due_ns == (prepared < 2 ? 0 : 1000000));
        ++prepared;
    }

    unsigned submit(unsigned i, unsigned end) {
        check(i == sent % 3 && i < end && end <= prepared - sent + i);
        if (sent == 0) check(end >= 2);
        // Scheduling delays can make later packets eligible, never earlier.
        if (sent + end - i > 2) check(replay::Clock::now() - before >= std::chrono::milliseconds(1));
        ++sent;
        return progress;  // Force a partial prefix even when several packets are due.
    }

    void finish_data(replay::Clock::time_point) {
        check(prepared == 4 && sent == 4 && !drained);
        drained = true;
    }

    void control(std::uint64_t next, std::uint16_t count) {
        check(next == sent + 1);
        if (count == 0) return;
        check(drained && count == mold::end_of_session && !finished);
        ++eos;
    }

    void finish_session() {
        check(drained && eos == 3 && !finished);
        finished = true;
    }
};

}  // namespace

int main() {
    jitter();
    replay::Options options{};
    options.batch = 3;
    const auto source = replay::inspect(std::as_bytes(std::span{input, sizeof(input) - 1}), 34);
    for (auto bad : {0u, 4u}) {
        Sender sender{bad};
        rejects([&] { replay::transmit(sender, options, source); });
        check(sender.sent == 1 && !sender.drained && sender.eos == 0);
    }
    Sender sender;
    replay::transmit(sender, options, source);
    check(sender.finished);
}
