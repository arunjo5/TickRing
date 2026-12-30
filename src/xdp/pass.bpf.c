#include <linux/bpf.h>
#include <bpf/bpf_helpers.h>

// Enable the driver's XDP rings on the dedicated zero-copy sender port.
// The application only transmits. Keep ARP and all other RX in the kernel.
SEC("xdp")
int tickring_pass(struct xdp_md *ctx)
{
    return XDP_PASS;
}

char pass_license[] SEC("license") = "GPL";
