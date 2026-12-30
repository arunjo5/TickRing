#pragma once

#include "frame.hpp"
#include "linux.hpp"

#include <net/if_arp.h>
#include <sys/ioctl.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <linux/if_link.h>

#include <filesystem>
#include <memory>

namespace replay {

inline bool private_pair(in_addr source, in_addr dest) {
    const auto a = ntohl(source.s_addr), b = ntohl(dest.s_addr);
    const auto same = [a, b](unsigned shift, std::uint32_t prefix) {
        return (a >> shift) == prefix && (b >> shift) == prefix;
    };
    return same(24, 10) || same(20, 0xac1) || same(16, 0xc0a8) || same(8, 0xc00002);
}

// Match the link coordinator. Never guess the neighbour, use a gateway MAC,
// accept a user-supplied source MAC or emit opportunistic discovery traffic.
inline Wire resolve(const Options& o) {
    if (!private_pair(o.interface, o.endpoint.sin_addr)) {
        throw std::runtime_error("expected private on-link unicast addresses");
    }
    const Fd ctl(checked(::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), "link control"));
    ifreq nic{};
    std::strcpy(nic.ifr_name, o.device);  // Checked against IFNAMSIZ by check_device.
    checked(::ioctl(ctl.value, SIOCGIFMTU, &nic), "interface MTU");
    if (nic.ifr_mtu < static_cast<int>(o.payload + 28)) throw std::runtime_error("payload exceeds link MTU");
    checked(::ioctl(ctl.value, SIOCGIFHWADDR, &nic), "interface MAC");
    if (nic.ifr_hwaddr.sa_family != ARPHRD_ETHER) throw std::runtime_error("expected Ethernet");
    arpreq peer{};
    std::memcpy(&peer.arp_pa, &o.endpoint, sizeof(o.endpoint));
    std::strcpy(peer.arp_dev, o.device);
    checked(::ioctl(ctl.value, SIOCGARP, &peer), "peer ARP entry (resolve before replay)");
    if (!(peer.arp_flags & ATF_COM) || peer.arp_ha.sa_family != ARPHRD_ETHER ||
        (peer.arp_ha.sa_data[0] & 1)) throw std::runtime_error("unresolved or non-unicast peer");
    Wire wire{};
    std::memcpy(wire.source_mac.data(), nic.ifr_hwaddr.sa_data, 6);
    std::memcpy(wire.destination_mac.data(), peer.arp_ha.sa_data, 6);
    std::memcpy(wire.source_ip.data(), &o.interface, 4);
    std::memcpy(wire.destination_ip.data(), &o.endpoint.sin_addr, 4);
    wire.source_port = o.source_port;
    wire.destination_port = ntohs(o.endpoint.sin_port);
    wire.session = o.session;
    return wire;
}

inline int xsk_check(int rc, const char* what) {
    if (rc < 0) throw std::system_error(-rc, std::generic_category(), what);
    return rc;
}

// Some native drivers (including i40e) only enable their XDP TX rings
// with a program attached. Closing our link FD detaches only our program.
inline int attach_pass(const char* device) {
    const unsigned index = ::if_nametoindex(device);
    if (!index) throw std::runtime_error("unknown TX device");
    const auto path = std::filesystem::read_symlink("/proc/self/exe").parent_path() / "pass.bpf.o";
    std::unique_ptr<bpf_object, decltype(&bpf_object__close)> obj(
        bpf_object__open_file(path.c_str(), nullptr), bpf_object__close);
    if (!obj) throw std::system_error(errno, std::generic_category(), path.string());
    xsk_check(bpf_object__load(obj.get()), "load pass program");
    const auto* prog = bpf_object__find_program_by_name(obj.get(), "tickring_pass");
    if (!prog) throw std::runtime_error("missing XDP pass program");
    bpf_link_create_opts opts{};
    opts.sz = sizeof(opts);
    opts.flags = XDP_FLAGS_DRV_MODE;
    return xsk_check(bpf_link_create(bpf_program__fd(prog), static_cast<int>(index), BPF_XDP, &opts),
                     "attach native TX pass link (device must be free)");
}

}  // namespace replay
