#pragma once

#include "linux.hpp"

#include <iostream>

namespace replay {

inline void set_timeout(int fd, int ms) {
    const timeval timeout{ms / 1000, (ms % 1000) * 1000};
    checked(::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)), "SO_RCVTIMEO");
}

inline void listen_on(int fd, const Endpoint& o, int timeout_ms,
                      int buffer = 16 * 1024 * 1024, int ifindex = 0) {
    // In the isolated network test we have CAP_NET_ADMIN. Enlarge just this
    // socket. An unprivileged check respects the kernel's ordinary buffer cap.
    if (::setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &buffer, sizeof(buffer)) < 0) {
        checked(::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer)), "SO_RCVBUF");
    }
    auto endpoint = o.endpoint;
    if (o.device) o.bind_device(fd);
    checked(::bind(fd, reinterpret_cast<sockaddr*>(&endpoint), sizeof(endpoint)), "bind");
    if (o.multicast()) {
        if (o.device) {
            if (!ifindex) {
                ifindex = static_cast<int>(::if_nametoindex(o.device));
                if (!ifindex) throw std::system_error(errno, std::generic_category(), o.device);
            }
            // Exclude memberships that other sockets joined on this host.
            const int all = 0;
            checked(::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_ALL, &all, sizeof(all)), "IP_MULTICAST_ALL");
        }
        const ip_mreqn membership{o.endpoint.sin_addr, o.interface, ifindex};
        checked(::setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &membership,
                             sizeof(membership)), "IP_ADD_MEMBERSHIP");
    }
    set_timeout(fd, timeout_ms);
    int actual = 0;
    socklen_t size = sizeof(actual);
    checked(::getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &actual, &size), "SO_RCVBUF");
    size = sizeof(endpoint);
    checked(::getsockname(fd, reinterpret_cast<sockaddr*>(&endpoint), &size), "getsockname");
    std::cout << "ready " << ntohs(endpoint.sin_port) << "\nreceive_buffer " << actual << '\n';
    if (o.device) std::cout << "rx_device " << o.device << '\n';
    std::cout.flush();
}

}  // namespace replay
