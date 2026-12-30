#pragma once

#include "program.hpp"

#include <xdp/xsk.h>
#include <poll.h>

namespace xdp {

// A frame is always owned by exactly one of the FILL queue, the driver,
// or this RX consumer. All ring operations use libxdp's acquire/release API.
class Socket {
public:
    static constexpr unsigned frame_size = 4096;

    explicit Socket(const Options& o) {
        // Copy mode needs one frame per RX slot and a spare batch for
        // outstanding returns. Zero-copy must also cover the NIC RX ring.
        const unsigned frames = o.ring + (o.zero_copy ? o.ring : replay::max_batch);
        bytes_ = static_cast<std::size_t>(frames) * frame_size;
        void* memory = nullptr;
        check(-::posix_memalign(&memory, static_cast<std::size_t>(::getpagesize()), bytes_), "allocate UMEM");
        area_.reset(memory);
        std::memset(memory, 0, bytes_);
        xsk_umem_config cfg{};
        cfg.frame_size = frame_size;
        // Keep unused slots for returns. The kernel can publish RX entries
        // before it publishes the corresponding FILL consumer index.
        cfg.fill_size = o.ring * 4;
        cfg.comp_size = o.ring;
        xsk_umem* pool = nullptr;
        check(xsk_umem__create(&pool, memory, bytes_, &fill_, &completion_, &cfg), "register UMEM");
        pool_.reset(pool);
        unsigned first;
        if (xsk_ring_prod__reserve(&fill_, frames, &first) != frames) {
            throw std::runtime_error("failed to prime FILL ring");
        }
        for (unsigned i = 0; i < frames; ++i) {
            *xsk_ring_prod__fill_addr(&fill_, first + i) = i * frame_size;
        }
        // Touch the unfilled part of this fresh mapping before publishing
        // anything. Only the initialized frame addresses go to the kernel.
        const auto page = static_cast<unsigned>(::getpagesize());
        for (auto i = frames; i < cfg.fill_size; i += static_cast<unsigned>(page / sizeof(__u64))) {
            *xsk_ring_prod__fill_addr(&fill_, i) = 0;
        }
        xsk_ring_prod__submit(&fill_, frames);

        xsk_socket_config socket_cfg{};
        socket_cfg.rx_size = o.ring;
        socket_cfg.libxdp_flags = XSK_LIBXDP_FLAGS__INHIBIT_PROG_LOAD;
        socket_cfg.xdp_flags = o.mode();
        socket_cfg.bind_flags = o.zero_copy ? XDP_ZEROCOPY : XDP_COPY;
        // On i40e with separate polling and IRQ cores, repeated poll(0)
        // kicks cost more than letting the driver service the RX queue.
        if (!o.implicit_wakeup) socket_cfg.bind_flags |= XDP_USE_NEED_WAKEUP;
        xsk_socket* socket = nullptr;
        check(xsk_socket__create(&socket, o.device, o.queue, pool, &rx_, nullptr, &socket_cfg),
              o.zero_copy ? "bind AF_XDP zero-copy" : "bind AF_XDP copy");
        socket_.reset(socket);
        // Fault in the read side of the descriptor ring before redirecting
        // traffic. These reads do not consume or publish any descriptors.
        const auto step = page / sizeof(xdp_desc);
        for (unsigned i = 0; i < o.ring; i += static_cast<unsigned>(step)) {
            const volatile auto* desc = xsk_ring_cons__rx_desc(&rx_, i);
            (void)desc->addr;
        }
        xdp_options opts{};
        socklen_t len = sizeof(opts);
        replay::checked(::getsockopt(fd(), SOL_XDP, XDP_OPTIONS, &opts, &len), "XDP_OPTIONS");
        if (!!(opts.flags & XDP_OPTIONS_ZEROCOPY) != o.zero_copy) {
            throw std::runtime_error("unexpected AF_XDP bind mode");
        }
    }

    [[nodiscard]] int fd() const { return xsk_socket__fd(socket_.get()); }
    [[nodiscard]] bool needs_wakeup() const { return xsk_ring_prod__needs_wakeup(&fill_); }

    void wait(int timeout) const {
        pollfd poll_fd{fd(), POLLIN, 0};
        if (::poll(&poll_fd, 1, timeout) < 0) {
            if (errno == EINTR) return;
            throw std::system_error(errno, std::generic_category(), "poll AF_XDP");
        }
        if (poll_fd.revents & (POLLERR | POLLHUP | POLLNVAL)) throw std::runtime_error("AF_XDP poll error");
    }

    unsigned receive(unsigned limit, auto&& process) {
        unsigned first;
        const auto n = xsk_ring_cons__peek(&rx_, limit, &first);
        if (!n) return 0;
        unsigned refill;
        // Every received frame was taken from this one FILL ring, so the
        // producer must have room to return it. No TX or shared UMEM here.
        if (xsk_ring_prod__reserve(&fill_, n, &refill) != n) throw std::runtime_error("FILL ownership error");
        for (unsigned i = 0; i < n; ++i) {
            const auto& desc = *xsk_ring_cons__rx_desc(&rx_, first + i);
            const auto base = desc.addr & ~static_cast<std::uint64_t>(frame_size - 1);
            if (desc.options || desc.addr >= bytes_ || desc.len > frame_size - (desc.addr - base)) {
                throw std::runtime_error("invalid or multi-buffer RX descriptor");
            }
            const auto* data = static_cast<const std::byte*>(xsk_umem__get_data(area_.get(), desc.addr));
            process(feed::Bytes{data, desc.len});
            *xsk_ring_prod__fill_addr(&fill_, refill + i) = base;
        }
        xsk_ring_cons__release(&rx_, n);
        xsk_ring_prod__submit(&fill_, n);
        return n;
    }

    bool report() const {
        xdp_statistics stats{};
        socklen_t len = sizeof(stats);
        replay::checked(::getsockopt(fd(), SOL_XDP, XDP_STATISTICS, &stats, &len), "XDP_STATISTICS");
        std::cout << "umem_bytes " << bytes_ << "\nrx_dropped " << stats.rx_dropped << "\nrx_invalid_descs " << stats.rx_invalid_descs
                  << "\nrx_ring_full " << stats.rx_ring_full
                  << "\nrx_fill_ring_empty_descs " << stats.rx_fill_ring_empty_descs << '\n';
        return !stats.rx_dropped && !stats.rx_invalid_descs && !stats.rx_ring_full &&
               !stats.rx_fill_ring_empty_descs;
    }

private:
    std::size_t bytes_;
    alignas(64) xsk_ring_prod fill_{};
    alignas(64) xsk_ring_cons rx_{};
    xsk_ring_cons completion_{};
    std::unique_ptr<void, decltype(&std::free)> area_{nullptr, std::free};
    std::unique_ptr<xsk_umem, decltype(&xsk_umem__delete)> pool_{nullptr, xsk_umem__delete};
    std::unique_ptr<xsk_socket, decltype(&xsk_socket__delete)> socket_{nullptr, xsk_socket__delete};
};

}  // namespace xdp
