#pragma once

// Shared between the XDP filter and userspace. Both fields are network order.
struct feed_endpoint {
    unsigned int address;
    unsigned short port;
};

struct feed_slice {
    unsigned int offset;
    unsigned int length;
    unsigned int ip_offset;
};

static inline unsigned int feed_be16(const unsigned char *p) {
    return ((unsigned int)p[0] << 8) | p[1];
}

static inline int feed_has(const unsigned char *p, const unsigned char *end, unsigned int n) {
#ifdef __BPF__
    // The verifier needs a direct comparison between packet and data_end.
    return p + n <= end;
#else
    // Avoid forming a pointer beyond the supplied buffer on short input.
    return (unsigned long)(end - p) >= n;
#endif
}

// Only unfragmented IPv4 UDP. On success return exactly the UDP payload,
// excluding Ethernet padding. Mold framing is checked by the shared handler.
static inline int feed_datagram(const unsigned char *data, const unsigned char *end,
                                const struct feed_endpoint *target, struct feed_slice *out) {
    if (!feed_has(data, end, 14)) return 0;
    unsigned int type = feed_be16(data + 12);
    const unsigned char *ip = data + 14;
    for (int tag = 0; tag < 2; ++tag) {
        if (type != 0x8100 && type != 0x88a8) break;
        if (!feed_has(ip, end, 4)) return 0;
        type = feed_be16(ip + 2);
        ip += 4;
    }
    if (type != 0x0800 || !feed_has(ip, end, 20)) return 0;
    if ((ip[0] >> 4) != 4 || ip[9] != 17 || (feed_be16(ip + 6) & 0x3fff)) return 0;
    unsigned int address;
    __builtin_memcpy(&address, ip + 16, sizeof(address));
    if (address != target->address) return 0;

    const unsigned int ihl = (ip[0] & 15u) * 4;
    if (ihl < 20 || !feed_has(ip, end, ihl)) return 0;
    const unsigned char *udp = ip + ihl;
    if (!feed_has(udp, end, 8)) return 0;
    unsigned short port;
    __builtin_memcpy(&port, udp + 2, sizeof(port));
    if (port != target->port) return 0;
    const unsigned int total = feed_be16(ip + 2);
    if (total < ihl + 8 || total > (unsigned long)(end - ip) || feed_be16(udp + 4) != total - ihl) return 0;

    out->offset = (unsigned int)(udp + 8 - data);
    out->length = total - ihl - 8;
    out->ip_offset = (unsigned int)(ip - data);
    return 1;
}
