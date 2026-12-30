#include "replay/dispatch.hpp"
#include "replay/tx_frames.hpp"
#include "replay/tx_link.hpp"

#include <xdp/xsk.h>

#include <algorithm>
#include <cstdlib>

namespace {

using namespace replay;

class XdpSender {
    static constexpr auto slots = TxFrames::slots, stride = TxFrames::stride;
    const XskOptions xsk_;
    FrameBuilder builder_;
    Fd pass_;
    alignas(64) xsk_ring_prod tx_{};
    alignas(64) xsk_ring_cons cq_{};
    xsk_ring_prod fill_{};
    std::unique_ptr<void, decltype(&std::free)> area_{nullptr, std::free};
    std::unique_ptr<xsk_umem, decltype(&xsk_umem__delete)> pool_{nullptr, xsk_umem__delete};
    std::unique_ptr<xsk_socket, decltype(&xsk_socket__delete)> socket_{nullptr, xsk_socket__delete};
    TxFrames frames_;
    std::array<xdp_desc, max_batch> batch_{};
    std::uint64_t kicks_ = 0, busy_ = 0, waits_ = 0, high_water_ = 0;
    std::int64_t drain_ns_ = 0;
    const bool timed_;
    Clock::time_point epoch_;
    Jitter completion_lag_;
    std::uint64_t data_packets_ = 0;

    int fd() const { return xsk_socket__fd(socket_.get()); }

    void kick() {
        if (!xsk_ring_prod__needs_wakeup(&tx_)) return;
        Clock::time_point until{};
        // Descriptors already belong to the kernel. Retry the wakeup only.
        for (;;) {
            ++kicks_;
            if (::sendto(fd(), nullptr, 0, MSG_DONTWAIT, nullptr, 0) >= 0) return;
            // In generic TX, EBUSY can mean NET_XMIT_DROP after the
            // descriptor completed. Never turn that into a successful trial.
            if (errno != EINTR && errno != EAGAIN && errno != ENOBUFS) {
                throw std::system_error(errno, std::generic_category(), "AF_XDP TX wakeup");
            }
            ++busy_;
            if (!xsk_ring_prod__needs_wakeup(&tx_)) return;
            const auto now = Clock::now();
            if (until == Clock::time_point{}) until = now + std::chrono::seconds(1);
            if (now >= until) throw std::runtime_error("TX wakeup stalled");
        }
    }

    void reap() {
        unsigned first;
        const auto n = xsk_ring_cons__peek(&cq_, slots, &first);
        if (!n) return;
        // Sample *after* acquiring the visible CQ prefix. This is an upper
        // bound on completion time, including polling and scheduling delay.
        const auto observed = timed_ ?
            std::chrono::duration_cast<Nanoseconds>(Clock::now() - epoch_).count() : 0;
        for (unsigned i = 0; i < n; ++i) {
            const auto due = frames_.complete(*xsk_ring_cons__comp_addr(&cq_, first + i));
            if (due >= 0) completion_lag_.record(observed - due);
        }
        xsk_ring_cons__release(&cq_, n);
    }

    void reclaim(bool drain) {
        const auto until = Clock::now() + std::chrono::seconds(1);
        for (;;) {
            reap();
            if (drain ? !frames_.outstanding() : !frames_.empty()) return;
            if (Clock::now() >= until) throw std::runtime_error("TX completions stalled");
            ++waits_;
            kick();
        }
    }

    xdp_desc prepare_frame(const Packet& packet) {
        if (frames_.empty()) [[unlikely]] reclaim(false);
        const auto addr = frames_.acquire(timed_ && !packet.blocks.empty() ? packet.due_ns : -1);
        auto* p = static_cast<std::byte*>(area_.get()) + addr;
        return {addr, builder_.write({p, stride}, packet), 0};
    }

    void publish(const xdp_desc* descriptors, unsigned n) {
        unsigned first;
        if (xsk_ring_prod__reserve(&tx_, n, &first) != n) [[unlikely]] {
            const auto until = Clock::now() + std::chrono::seconds(1);
            do {
                ++waits_;
                reap();
                kick();
                if (Clock::now() >= until) throw std::runtime_error("TX ring stalled");
            } while (xsk_ring_prod__reserve(&tx_, n, &first) != n);
        }
        for (unsigned i = 0; i < n; ++i) {
            frames_.publish(descriptors[i].addr);
            *xsk_ring_prod__tx_desc(&tx_, first + i) = descriptors[i];
        }
        xsk_ring_prod__submit(&tx_, n);
        high_water_ = std::max(high_water_, frames_.outstanding());
        kick();
    }

public:
    XdpSender(const Options& o, XskOptions xsk)
        : xsk_(xsk), builder_(resolve(o)), pass_(xsk.zero_copy ? attach_pass(o.device) : -1),
          timed_(o.pacing.mode != Mode::unlimited) {
        const auto queues = std::filesystem::path("/sys/class/net") / o.device / "queues";
        if (!std::filesystem::is_directory(queues / ("tx-" + std::to_string(xsk.queue)))) {
            throw std::runtime_error("TX queue does not exist");
        }
        // The pinned sender first-touches UMEM before the start barrier. In
        // native mode the NIC also needs separate RX buffers for XDP_PASS.
        const unsigned rx = xsk.zero_copy ? 8192 : 0;
        const auto bytes = (slots + rx) * stride;
        void* memory = nullptr;
        const auto page = static_cast<unsigned>(::getpagesize());
        xsk_check(-::posix_memalign(&memory, page, bytes), "allocate TX UMEM");
        area_.reset(memory);
        std::memset(memory, 0, bytes);
        xsk_umem_config cfg{};
        cfg.frame_size = stride;
        cfg.comp_size = slots;
        cfg.fill_size = std::max(rx, slots);
        xsk_umem* pool = nullptr;
        xsk_check(xsk_umem__create(&pool, memory, bytes, &fill_, &cq_, &cfg), "register TX UMEM");
        pool_.reset(pool);
        if (rx) {
            unsigned first;
            if (xsk_ring_prod__reserve(&fill_, rx, &first) != rx) throw std::runtime_error("prime TX-side FILL");
            for (unsigned i = 0; i < rx; ++i) {
                *xsk_ring_prod__fill_addr(&fill_, first + i) = (slots + i) * stride;
            }
            xsk_ring_prod__submit(&fill_, rx);
        }
        xsk_socket_config sc{};
        sc.tx_size = slots;
        sc.libxdp_flags = XSK_LIBXDP_FLAGS__INHIBIT_PROG_LOAD;
        sc.bind_flags = XDP_USE_NEED_WAKEUP | (xsk.zero_copy ? XDP_ZEROCOPY : XDP_COPY);
        sc.xdp_flags = XDP_FLAGS_DRV_MODE;
        xsk_socket* socket = nullptr;
        xsk_check(xsk_socket__create(&socket, o.device, xsk.queue, pool, nullptr, &tx_, &sc),
                  xsk.zero_copy ? "bind AF_XDP TX zero-copy" : "bind AF_XDP TX copy");
        socket_.reset(socket);
        xdp_options mode{};
        socklen_t len = sizeof(mode);
        checked(::getsockopt(fd(), SOL_XDP, XDP_OPTIONS, &mode, &len), "TX XDP_OPTIONS");
        if (!!(mode.flags & XDP_OPTIONS_ZEROCOPY) != xsk.zero_copy) {
            throw std::runtime_error("unexpected TX bind mode");
        }
        for (unsigned i = 0; i < slots; i += page / static_cast<unsigned>(sizeof(xdp_desc))) {
            *xsk_ring_prod__tx_desc(&tx_, i) = {};
        }
        for (unsigned i = 0; i < slots; i += page / static_cast<unsigned>(sizeof(__u64))) {
            const volatile auto* p = xsk_ring_cons__comp_addr(&cq_, i);
            (void)*p;
        }
    }

    // Native XDP attachment may reset a port. Re-read both MACs after
    // the coordinator checks connectivity and before starting the clock.
    void refresh_link(const Options& o) { builder_ = FrameBuilder(resolve(o)); }

    void start(Clock::time_point epoch) { epoch_ = epoch; }

    bool pending() {
        if (!frames_.outstanding()) return false;
        reap();
        return frames_.outstanding() != 0;
    }

    void prepare(unsigned i, const Packet& packet) {
        if (!i && frames_.outstanding()) reap();
        batch_[i] = prepare_frame(packet);
        ++data_packets_;
    }

    unsigned submit(unsigned first, unsigned end) {
        publish(batch_.data() + first, end - first);
        return end - first;
    }

    void control(std::uint64_t next, std::uint16_t count) {
        // Heartbeats can fall between batches or within a prepared batch.
        const auto frame = prepare_frame({{}, next, count, 0});
        publish(&frame, 1);
    }

    void finish_data(Clock::time_point stop) {
        reclaim(true);
        drain_ns_ = std::chrono::duration_cast<Nanoseconds>(Clock::now() - stop).count();
    }

    void finish_session() {
        reclaim(true);
        xdp_statistics stats{};
        socklen_t len = sizeof(stats);
        checked(::getsockopt(fd(), SOL_XDP, XDP_STATISTICS, &stats, &len), "TX XDP_STATISTICS");
        std::cout << "tx_backend af_xdp\ntx_bind_mode " << (xsk_.zero_copy ? "zero-copy" : "copy")
                  << "\ntx_queue " << xsk_.queue << "\ntx_submitted " << frames_.submitted()
                  << "\ntx_completed " << frames_.completed() << "\ntx_outstanding " << frames_.outstanding()
                  << "\ntx_invalid_descs " << stats.tx_invalid_descs << "\ntx_data_drain_ns " << drain_ns_
                  << "\ntx_kicks " << kicks_ << "\ntx_busy " << busy_ << "\ntx_waits " << waits_
                  << "\ntx_unreaped_peak " << high_water_ << '\n';
        if (timed_) completion_lag_.report(data_packets_, "tx_completion");
        if (!frames_.idle() || stats.tx_invalid_descs) throw std::runtime_error("unclean TX completion");
    }
};

}  // namespace

int main(int argc, char** argv) try {
    replay::XskOptions xsk;
    const auto o = replay::options(argc, argv, true, &xsk);
    replay::run_sender(o, [&] {
        // AF_XDP release defers pool teardown to a kernel worker. Only
        // retry EBUSY before the barrier, with a fresh socket and UMEM.
        for (unsigned attempt = 0;; ++attempt) {
            try {
                return XdpSender(o, xsk);
            } catch (const std::system_error& e) {
                if (e.code().value() != EBUSY || attempt == 4) throw;
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
        }
    });
} catch (const std::exception& error) {
    std::cerr << "xdp-replay: " << error.what() << '\n';
    return 1;
}
