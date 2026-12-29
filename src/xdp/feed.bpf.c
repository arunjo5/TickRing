#include <linux/bpf.h>
#include <bpf/bpf_endian.h>
#include <bpf/bpf_helpers.h>

#include "abi.h"

const volatile struct feed_config config;

struct {
    __uint(type, BPF_MAP_TYPE_XSKMAP);
    __uint(max_entries, 1);
    __type(key, __u32);
    __type(value, __u32);
} sockets SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, 1);
    __type(key, __u32);
    __type(value, struct feed_counters);
} counters SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, FEED_STAMPS);
    __uint(map_flags, BPF_F_MMAPABLE);
    __type(key, __u32);
    __type(value, struct feed_stamp);
} stamps SEC(".maps");

SEC("xdp")
int tickring(struct xdp_md *ctx) {
    // Identical clock boundary before parsing on the pass and redirect paths.
    const __u64 now = config.timed ? bpf_ktime_get_ns() : 0;
    const unsigned char *data = (void *)(long)ctx->data;
    const unsigned char *end = (void *)(long)ctx->data_end;
    const struct feed_endpoint target = {config.target.address, config.target.port};
    struct feed_slice slice;
    if (!feed_datagram(data, end, &target, &slice)) return XDP_PASS;

    const __u32 zero = 0;
    struct feed_counters *stats = bpf_map_lookup_elem(&counters, &zero);
    if (!stats) return XDP_PASS;
    if (ctx->rx_queue_index != config.queue) {
        stats->other_queue++;
        stats->last_other_queue = ctx->rx_queue_index;
        return XDP_PASS;
    }
    stats->matched++;
    if (config.timed && slice.length >= 20) {
        // Re-check the exact scalar used for pointer arithmetic. The maximum
        // is Ethernet + two VLAN tags + a 60-byte IPv4 header + UDP.
        __u64 offset = slice.offset;
        barrier_var(offset);
        if (offset > 90) return XDP_PASS;
        const unsigned char *mold = data + offset;
        if (mold + 20 > end) return XDP_PASS;
        const unsigned int count = feed_be16(mold + 18);
        if (count && count != 0xffff) {
            __u64 raw;
            __builtin_memcpy(&raw, mold + 10, sizeof(raw));
            const __u64 sequence = bpf_be64_to_cpu(raw);
            const __u32 index = sequence & (FEED_STAMPS - 1);
            struct feed_stamp *stamp = bpf_map_lookup_elem(&stamps, &index);
            if (!stamp || stamp->ns) {
                stats->collisions++;
            } else {
                stamp->sequence = sequence;
                stamp->ns = now;
            }
        }
    }
    if (config.pass) return XDP_PASS;
    const int action = bpf_redirect_map(&sockets, 0, XDP_PASS);
    if (action != XDP_REDIRECT) stats->redirect_errors++;
    return action;
}

char tickring_license[] SEC("license") = "GPL";
