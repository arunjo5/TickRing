#pragma once

#include "options.hpp"
#include "../receive/sinks.hpp"

#include <bpf/bpf.h>
#include <bpf/libbpf.h>

#include <filesystem>
#include <memory>

namespace xdp {

inline int check(int result, const char* operation) {
    if (result < 0) throw std::system_error(-result, std::generic_category(), operation);
    return result;
}

// The link fd owns only this attachment. Closing it (even on process exit)
// restores the interface without detaching a program belonging to another user.
class Program {
public:
    explicit Program(const Options& o) {
        const auto path = std::filesystem::read_symlink("/proc/self/exe").parent_path() / "feed.bpf.o";
        object_.reset(bpf_object__open_file(path.c_str(), nullptr));
        if (!object_) throw std::system_error(errno, std::generic_category(), path.string());
        const feed_config cfg{o.target(), o.queue, o.latency, o.pass};
        auto* rodata = map(".rodata");
        check(bpf_map__set_initial_value(rodata, &cfg, sizeof(cfg)), "set XDP filter");
        if (!o.latency) check(bpf_map__set_max_entries(map("stamps"), 1), "shrink idle clock map");
        check(bpf_object__load(object_.get()), "load XDP program");
    }

    [[nodiscard]] replay::Fd attach(const Options& o, int xsk_fd = -1) const {
        if (!o.pass) {
            const unsigned key = 0;
            check(bpf_map_update_elem(fd("sockets"), &key, &xsk_fd, BPF_ANY), "populate XSKMAP");
        }
        const auto* prog = bpf_object__find_program_by_name(object_.get(), "tickring");
        if (!prog) throw std::runtime_error("missing tickring XDP program");
        bpf_link_create_opts opts{};
        opts.sz = sizeof(opts);
        opts.flags = o.mode();
        return replay::Fd(check(bpf_link_create(bpf_program__fd(prog), static_cast<int>(o.index),
                                               BPF_XDP, &opts),
                                "attach XDP link (device must be free and support requested mode)"));
    }

    [[nodiscard]] int fd(const char* name) const { return bpf_map__fd(map(name)); }

    bool finish(const replay::Fd& link, const Options& o, const feed::Handler& handler) const {
        // Stop redirecting as soon as the receive loop finishes. In
        // particular, do not leave an idle XSK live during rank selection.
        check(bpf_link_detach(link.value), "detach XDP link");
        const unsigned key = 0;
        std::vector<feed_counters> values(static_cast<unsigned>(check(libbpf_num_possible_cpus(), "CPU count")));
        check(bpf_map_lookup_elem(fd("counters"), &key, values.data()), "read XDP counters");
        feed_counters total{};
        for (std::size_t cpu = 0; cpu < values.size(); ++cpu) {
            const auto& row = values[cpu];
            if (row.matched) std::cout << "xdp_matched_cpu_" << cpu << ' ' << row.matched << '\n';
            if (row.other_queue) {
                std::cout << "xdp_last_other_queue_cpu_" << cpu << ' ' << row.last_other_queue << '\n';
            }
            total.matched += row.matched;
            total.other_queue += row.other_queue;
            total.collisions += row.collisions;
            total.redirect_errors += row.redirect_errors;
        }
        std::cout << "xdp_mode " << (o.native ? "native" : "generic") << "\nqueue " << o.queue
                  << "\nxdp_action " << (o.pass ? "pass" : "redirect")
                  << "\nxdp_matched " << total.matched << "\nxdp_other_queue " << total.other_queue
                  << "\nstamp_collisions " << total.collisions
                  << "\nredirect_errors " << total.redirect_errors << '\n';
        return total.matched == handler.data_packets + handler.heartbeats + handler.end_markers &&
               !total.other_queue && !total.collisions && !total.redirect_errors;
    }

private:
    bpf_map* map(const char* name) const {
        auto* result = bpf_object__find_map_by_name(object_.get(), name);
        if (!result) throw std::runtime_error(std::string("missing BPF map ") + name);
        return result;
    }
    std::unique_ptr<bpf_object, decltype(&bpf_object__close)> object_{nullptr, bpf_object__close};
};

// Both transport paths use the same BPF clock, sequence lookup and callback.
// One RX queue publishes before delivery. The RX ring's release/acquire or
// the socket queue lock orders both BPF stores before this read. The BPF
// stores are not themselves a release operation. Reuse is permitted only
// after this reader releases ns and the producer observes the empty slot.
class Stamps {
public:
    explicit Stamps(const Program& program) {
        void* data = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED,
                            program.fd("stamps"), 0);
        if (data == MAP_FAILED) throw std::system_error(errno, std::generic_category(), "map timestamps");
        // Force writable PTEs before attaching the program. MAP_POPULATE
        // alone still incurred first-write faults on this BPF map.
        std::memset(data, 0, size);
        slots_ = static_cast<feed_stamp*>(data);
    }
    ~Stamps() { ::munmap(slots_, size); }
    Stamps(const Stamps&) = delete;
    Stamps& operator=(const Stamps&) = delete;

    std::uint64_t take(std::uint64_t sequence) {
        auto& stamp = slots_[sequence & (FEED_STAMPS - 1)];
        const auto ns = __atomic_load_n(&stamp.ns, __ATOMIC_ACQUIRE);
        const auto arrival = stamp.sequence == sequence ? ns : 0;
        __atomic_store_n(&stamp.ns, 0, __ATOMIC_RELEASE);
        return arrival;
    }

private:
    static constexpr std::size_t size = sizeof(feed_stamp) * FEED_STAMPS;
    feed_stamp* slots_;
};

class Latency : public udp::TimedDecode<CLOCK_MONOTONIC> {
    Stamps stamps_;

public:
    Latency(std::size_t count, const Program& program) : TimedDecode(count), stamps_(program) {}
    void begin_packet(std::uint64_t sequence) { arrival_ns = stamps_.take(sequence); }
};

}  // namespace xdp
