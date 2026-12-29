#pragma once

#include "../udp/options.hpp"
#include "sinks.hpp"

#include <sys/resource.h>
#include <chrono>
#include <type_traits>

namespace udp {

struct BatchStats {
    using Time = std::chrono::steady_clock::time_point;
    std::uint64_t batches = 0, empty_polls = 0;
    unsigned largest_batch = 0;
    Time first_decode{}, last_decode{};
    std::uint64_t first_messages = 0;

    // Reuse the timeout clock read after each batch. Only messages decoded
    // after the first data batch belong to the receiver-local time span.
    void decoded(Time now, std::uint64_t messages, std::uint64_t expected) {
        if (first_messages == 0 && messages != 0) {
            first_decode = now;
            first_messages = messages;
        }
        if (messages == expected && last_decode == Time{}) last_decode = now;
    }
};

template<class Sink>
bool report(const Options& o, const feed::Handler& handler, Sink& sink,
            const BatchStats& stats, bool transport_ok,
            const rusage& before, const rusage& after) {
    const auto micros = [](timeval t) { return t.tv_sec * 1000000LL + t.tv_usec; };
    const auto cpu = micros(after.ru_stime) - micros(before.ru_stime) +
                     micros(after.ru_utime) - micros(before.ru_utime);
    const auto& seq = handler.sequence();
    bool ok = handler.clean() && transport_ok;
    std::cout << "wait " << (o.spin ? "spin" : "block") << "\nbatch " << o.batch
              << "\nreceiver_cpu_us " << cpu
              << "\nreceiver_major_faults " << after.ru_majflt - before.ru_majflt
              << "\nreceiver_minor_faults " << after.ru_minflt - before.ru_minflt
              << "\nbatches " << stats.batches << "\nlargest_batch " << stats.largest_batch
              << "\nempty_polls " << stats.empty_polls
              << "\nmessages " << handler.messages << "\ndata_packets " << handler.data_packets
              << "\nheartbeats " << handler.heartbeats << "\nend_markers " << handler.end_markers
              << "\ngaps " << seq.gaps() << "\nmissing " << handler.missing()
              << "\nundelivered " << o.expected - handler.messages
              << "\nlate " << seq.late() << "\nduplicates " << seq.duplicates()
              << "\nmalformed " << handler.malformed << "\nerrors " << seq.errors()
              << "\nend_of_session " << seq.ended() << '\n';
    for (std::size_t i = 0; i < handler.by_type.size(); ++i) {
        if (handler.by_type[i]) std::cout << "type_" << static_cast<char>(i) << ' ' << handler.by_type[i] << '\n';
    }
    if constexpr (std::is_same_v<Sink, Verify>) {
        std::cout << "matched_prefix_bytes " << sink.matched()
                  << "\nreference_messages " << sink.records() << '\n';
        if (const auto error = sink.error(); !error.empty()) {
            std::cout << "reference_error " << error
                      << "\nreference_first_unmatched " << sink.records() + 1 << '\n';
            ok = false;
        }
    }
    if constexpr (requires { sink.complete(); }) {
        sink.report(ok);
        ok = ok && sink.complete();
    }
    if (ok) {
        const auto ns = [](BatchStats::Time t) {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
        };
        std::cout << "first_decode_batch_ns " << ns(stats.first_decode)
                  << "\nfirst_decode_batch_messages " << stats.first_messages
                  << "\nlast_decode_batch_ns " << ns(stats.last_decode) << '\n';
    }
    if (!seq.ended()) std::cerr << "timed out before end of session\n";
    if (!ok) std::cerr << "incomplete or invalid feed, see counters\n";
    return ok;
}

}  // namespace udp
