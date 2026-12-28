#!/usr/bin/env bash
# Unscored Linux diagnostics. KernelLens and perf never run together.
set -euo pipefail
if [[ $# -lt 3 || ! -f $1 || ! $2 =~ ^[1-9][0-9]*$ || ! -x ${KERNELLENS:-} ]]; then
    echo "usage: KERNELLENS=/path/to/latency-tracer $0 FILE EXPECTED NEW_DIR [replay options]" >&2
    exit 2
fi
file=$1
expected=$2
out=$3
shift 3
root=$(dirname "$0")/..
build=${BUILD_DIR:-"$root/build"}
mkdir -- "$out"
{
    uname -rm
    lscpu
    perf --version
    sha256sum -- "$KERNELLENS" "$file" "$build"/{itch-replay,udp-recv,xdp-recv,feed.bpf.o}
} >"$out/host.txt"

check_trace() {
    python3 - "$1.jsonl" "$2" <<'PY'
import json
import sys

with open(sys.argv[1]) as source:
    header, *samples = map(json.loads, source)
if header["pid"] != int(sys.argv[2]) or not samples or not samples[-1]["final"]:
    sys.exit("missing final KernelLens snapshot for the receiver")
final = samples[-1]
for name in ("sched", "block"):
    h = final[name]
    if len(h["buckets"]) != 64 or sum(h["buckets"]) != h["samples"]:
        sys.exit(f"invalid {name} histogram")
    print(name, "samples", h["samples"], "total_ns", h["total_ns"], "max_ns", h["max_ns"])
critical = ("sched_start_dropped", "block_start_dropped", "sched_read_failed", "block_read_failed",
            "sched_cgroup_unavailable", "block_stale_start", "clock_regression", "block_completion_error")
if any(final["diagnostics"][key] for key in critical):
    sys.exit(f'KernelLens reported errors {final["diagnostics"]}')
PY
}

# The sender handles some veth receive work. Report its task separately.
# Discard binary startup, source preparation and post-session draining.
report() {
    local prefix=$1 cmd=$2 start=$3 stop=$4 window
    printf -v window '%d.%09d,%d.%09d' "$((start/1000000000))" "$((start%1000000000))" \
        "$((stop/1000000000))" "$((stop%1000000000))"
    # Root reads perf.data. The caller owns the text report.
    # shellcheck disable=SC2024
    sudo perf report -i "$prefix.data" --stdio --no-children --comms "$cmd" \
        --time "$window" --percentage relative --percent-limit 0 -n >"$prefix-$cmd.txt"
    grep -Eq '^[[:space:]]*[0-9.]+%' "$prefix-$cmd.txt" || {
        echo "no perf samples for $cmd in $window, use a longer replay" >&2
        exit 1
    }
}

for tool in kernellens perf; do
    for path in udp xdp; do
        prefix="$out/$path-$tool"
        record=()
        rcvbuf=
        if [[ $path == udp ]]; then rcvbuf=${RX_RCVBUF:-}; fi
        if [[ $tool == perf ]]; then
            record=(perf record --clockid mono -F 997 -e cpu-clock -o "$prefix.data" --)
        fi
        echo "Profiling $path with $tool"
        sudo "${record[@]}" env TICKRING_PROFILE="$tool" KERNELLENS="$KERNELLENS" TRACE_PREFIX="$prefix" \
            BUILD_DIR="$build" TX_CPU="${TX_CPU:-2}" RX_CPU="${RX_CPU:-3}" TX_CHECKSUM=software \
            RX_MODE=throughput RX_EXPECT="$expected" RX_PATH="$path" RX_RCVBUF="$rcvbuf" \
            RX_WAIT="${RX_WAIT:-spin}" RX_BATCH="${RX_BATCH:-8}" XDP_MODE="${XDP_MODE:-native}" \
            XDP_BIND="${XDP_BIND:-copy}" XDP_RING="${XDP_RING:-}" \
            "$root/scripts/replay-netns.sh" "$file" "$@" 2>&1 | tee "$prefix.log"
        if [[ $tool == kernellens ]]; then
            check_trace "$prefix" "$(awk '/^receiver_pid / {print $2}' "$prefix.log")" | tee "$prefix.txt"
        else
            start=$(awk '/^send_start_ns / {print $2}' "$prefix.log")
            elapsed=$(awk '/^elapsed_ns / {print $2}' "$prefix.log")
            finish=$(awk '/^last_decode_batch_ns / {print $2}' "$prefix.log")
            [[ $start && $elapsed && $finish ]] || { echo "missing timing boundaries" >&2; exit 1; }
            report "$prefix" itch-replay "$start" "$((start+elapsed))"
            report "$prefix" "$path-recv" "$start" "$finish"
        fi
    done
done
