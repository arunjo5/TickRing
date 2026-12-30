#pragma once

#include "plan.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <string_view>
#include <system_error>

namespace replay {

inline int checked(int rc, const char* operation) {
    if (rc < 0) throw std::system_error(errno, std::generic_category(), operation);
    return rc;
}

struct Fd {
    explicit Fd(int fd) : value(fd) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { if (value >= 0) ::close(value); }
    const int value;
};

class File {
public:
    explicit File(const char* path) {
        const Fd file(checked(::open(path, O_RDONLY | O_CLOEXEC), path));
        struct stat info{};
        checked(::fstat(file.value, &info), "fstat");
        if (!S_ISREG(info.st_mode) || info.st_size <= 0) {
            throw std::runtime_error("provide a nonempty, uncompressed regular file");
        }
        const auto size = static_cast<std::size_t>(info.st_size);
        void* data = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, file.value, 0);
        if (data == MAP_FAILED) throw std::system_error(errno, std::generic_category(), "mmap");
        bytes_ = {static_cast<std::byte*>(data), size};
    }

    File(const File&) = delete;
    File& operator=(const File&) = delete;
    ~File() { ::munmap(bytes_.data(), bytes_.size()); }
    Bytes bytes() const { return bytes_; }

private:
    std::span<std::byte> bytes_;
};

inline in_addr ipv4(const char* ip) {
    in_addr address{};
    if (::inet_pton(AF_INET, ip, &address) != 1) {
        throw std::runtime_error(std::string("invalid IPv4 address: ") + ip);
    }
    return address;
}

template <class T>
T number(std::string_view text, T low, T high) {
    T value{};
    const auto end = text.data() + text.size();
    const auto [last, error] = std::from_chars(text.data(), end, value);
    if (error != std::errc{} || last != end || !(value >= low && value <= high)) {
        throw std::runtime_error("invalid number: " + std::string(text));
    }
    return value;
}

inline constexpr unsigned max_batch = 64;
inline constexpr std::size_t mtu_payload = 1472;  // 1500 - IPv4 - UDP.

struct Endpoint {
    sockaddr_in endpoint{};
    in_addr interface{};
    const char* device = nullptr;
    mold::Session session{'T','I','C','K','R','I','N','G','0','1'};
    bool multicast() const { return IN_MULTICAST(ntohl(endpoint.sin_addr.s_addr)); }

    void check_device(bool sender) const {
        if (!device) return;
        const std::string_view name(device);
        if (name.empty() || name.size() >= IFNAMSIZ) throw std::runtime_error("invalid device name");
        const auto destination = endpoint.sin_addr.s_addr;
        if (destination == INADDR_ANY || destination == INADDR_BROADCAST ||
            (ntohl(destination) >> 24) == IN_LOOPBACKNET) {
            throw std::runtime_error("device-bound feed requires a non-loopback destination");
        }
        const auto local = sender || multicast() ? interface.s_addr : destination;
        if (local == INADDR_ANY || IN_MULTICAST(ntohl(local))) {
            throw std::runtime_error("--device requires a local --interface IPv4");
        }

        // Linux can deliver to an address owned by another port in this
        // namespace without traversing the link. Check all local addresses.
        ifaddrs* list = nullptr;
        checked(::getifaddrs(&list), "getifaddrs");
        bool assigned = false, local_target = false;
        for (auto* item = list; item; item = item->ifa_next) {
            if (!item->ifa_addr || item->ifa_addr->sa_family != AF_INET) continue;
            const auto address = reinterpret_cast<const sockaddr_in*>(item->ifa_addr)->sin_addr.s_addr;
            if (address == destination) local_target = true;
            if (address == local && name == item->ifa_name && !(item->ifa_flags & IFF_LOOPBACK)) assigned = true;
        }
        ::freeifaddrs(list);
        if (sender && local_target) throw std::runtime_error("destination is local to the sender namespace");
        if (!assigned) throw std::runtime_error("local IPv4 is not assigned to the selected non-loopback device");
    }

    void bind_device(int fd) const {
        const auto size = static_cast<socklen_t>(std::string_view(device).size() + 1);
        checked(::setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, device, size), "SO_BINDTODEVICE");
    }

    void set_session(std::string_view value) {
        if (value.size() != session.size() ||
            !std::all_of(value.begin(), value.end(), [](char c) { return c >= 32 && c <= 126; })) {
            throw std::runtime_error("session must contain exactly 10 printable ASCII characters");
        }
        std::copy(value.begin(), value.end(), session.begin());
    }
};

struct Options : Endpoint {
    const char* file;
    std::uint16_t source_port = 0;
    std::size_t offset = 0;
    std::uint64_t limit = 0;
    std::size_t payload = mtu_payload;
    unsigned batch = 32;
    bool gso = false;
    bool wait_start = false;
    Pacing pacing{};
    int timeout_ms = 30000;
};

struct XskOptions {
    unsigned queue = 0;
    bool zero_copy = false;
};

inline Options options(int argc, char** argv, bool sender, XskOptions* xsk = nullptr) {
    if (argc < 4) {
        throw std::runtime_error(std::string("usage: ") + argv[0] +
            " FILE IPV4 PORT [--interface LOCAL_IPV4] [--session TEN_CHARS] [--limit MESSAGES]" +
            (sender ? " [--offset BYTES] [--device IFNAME --source-port N] [--speed FACTOR | --rate MSG_PER_SEC | --max]"
                      " [--batch 1..64] [--payload 34..1472] [--wait-start]"
                      + std::string(xsk ? " --bind copy|zero-copy [--queue N]" : " [--gso]")
                    : " [--timeout-ms MS]"));
    }
    Options o{{}, argv[1]};
    o.endpoint.sin_family = AF_INET;
    o.endpoint.sin_addr = ipv4(argv[2]);
    o.endpoint.sin_port = htons(number<std::uint16_t>(argv[3], sender ? 1 : 0, 65535));
    bool paced = false, has_interface = false, binding = false, queue = false;
    for (int i = 4; i < argc; ++i) {
        const std::string_view key = argv[i];
        auto arg = [&] {
            if (++i == argc) throw std::runtime_error("missing value for " + std::string(key));
            return argv[i];
        };
        if (key == "--limit") {
            o.limit = number<std::uint64_t>(arg(), 1, UINT64_MAX);
        } else if (sender && key == "--offset") {
            o.offset = number<std::size_t>(arg(), 0, SIZE_MAX);
        } else if (key == "--interface" && (o.multicast() || sender)) {
            o.interface = ipv4(arg());
            has_interface = true;
        } else if (sender && key == "--device" && !o.device) {
            o.device = arg();
        } else if (sender && key == "--source-port" && !o.source_port) {
            o.source_port = number<std::uint16_t>(arg(), 1, 65535);
        } else if (key == "--session") {
            o.set_session(arg());
        } else if (!sender && key == "--timeout-ms") {
            o.timeout_ms = number<int>(arg(), 1, INT32_MAX);
        } else if (sender && key == "--payload") {
            o.payload = number<std::size_t>(arg(), 34, mtu_payload);
        } else if (sender && key == "--batch") {
            o.batch = number<unsigned>(arg(), 1, max_batch);
        } else if (sender && key == "--wait-start") {
            o.wait_start = true;
        } else if (xsk && key == "--bind" && !binding) {
            const std::string_view mode(arg());
            if (mode != "copy" && mode != "zero-copy") throw std::runtime_error("invalid --bind mode");
            binding = true;
            xsk->zero_copy = mode == "zero-copy";
        } else if (xsk && key == "--queue" && !queue) {
            xsk->queue = number<unsigned>(arg(), 0, 65535);
            queue = true;
        } else if (sender && !xsk && key == "--gso") {
            o.gso = true;
        } else if (sender && (key == "--max" || key == "--speed" || key == "--rate")) {
            if (paced) throw std::runtime_error("choose one pacing mode");
            paced = true;
            if (key == "--max") o.pacing = {Mode::unlimited, 0};
            else if (key == "--rate") o.pacing = {Mode::fixed_rate, number<double>(arg(), 1, 1e9)};
            else o.pacing = {Mode::exchange_time, number<double>(arg(), 0.001, 1e9)};
        } else {
            throw std::runtime_error("unsupported option for this endpoint: " + std::string(key));
        }
    }
    if (bool(o.device) != bool(o.source_port)) {
        throw std::runtime_error("use --device and --source-port together");
    }
    if (xsk && (!binding || !o.device || !has_interface || o.multicast())) {
        throw std::runtime_error("AF_XDP TX requires unicast, --device, --interface, --source-port and --bind");
    }
    if (o.offset && !o.limit) throw std::runtime_error("--offset requires --limit");
    if (has_interface && !o.multicast() && !o.device) {
        throw std::runtime_error("unicast --interface requires --device");
    }
    o.check_device(sender);
    return o;
}

}  // namespace replay
