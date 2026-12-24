#!/usr/bin/env bash
# Linux development comparison. Keep stdout for both endpoints' raw counters.
# WORKLOADS=close CONFIGS="spin:8 spin:16 spin:32" ./bench/udp.sh build/day.itch
set -euo pipefail
if [[ $# != 1 || ! -f $1 ]] || [[ $(stat -c%s "$1") != 8251407909 ]]; then
    echo "usage: $0 UNCOMPRESSED_12302019_ITCH_FILE" >&2
    exit 2
fi
day=$1
root=$(dirname "$0")/..
build=${BUILD_DIR:-"$root/build"}
read -r -a workloads <<< "${WORKLOADS:-regular open close day}"
read -r -a configs <<< "${CONFIGS:-block:1 block:8 spin:8}"
for config in "${configs[@]}"; do
    [[ $config =~ ^(block|spin):([1-9]|[1-5][0-9]|6[0-4])$ ]] || {
        echo "invalid receiver configuration: $config" >&2
        exit 2
    }
done

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
slice() {
    dd if="$day" of="$tmp/$1.itch" bs=1M skip="${2}B" count="${3}B" status=none
    sha256sum --check - <<< "$4  $tmp/$1.itch"
}
slice regular 2900020028 1869636  8fe8cb286e1ce01f368e431d344a4d00b17afd5292565ac91e70a03c9cb758ca
slice open     226690229 19832900 8ddd2ca132fb2522fc18dfc2cf5454860c7cda0af688bb8778053615094b9100
slice close   8181969927 22354929 3ad10fe1663547a193ad8d0e3e275ff2c5d9f349703133f3a3bf9a7ac0dda95e

# Reverse the order on the second pass to reduce bias from drift over time.
order=("${configs[@]}")
for ((i=${#configs[@]}-1; i>=0; --i)); do order+=("${configs[i]}"); done
rc=0
for workload in "${workloads[@]}"; do
    file="$tmp/$workload.itch"
    mode=latency
    args=(--speed 1 --gso)
    case $workload in
        regular) expected=61377 ;;
        open) expected=527644 ;;
        close) expected=1013496 ;;
        day)
            file=$day
            mode=throughput
            expected=20000000
            args=(--max --limit "$expected") ;;
        *) echo "unknown workload: $workload" >&2; exit 2 ;;
    esac
    for config in "${order[@]}"; do
        wait_mode=${config%:*}
        batch=${config#*:}
        echo "RUN $workload $wait_mode $batch"
        if ! sudo env BUILD_DIR="$build" TX_CPU="${TX_CPU:-2}" RX_CPU="${RX_CPU:-3}" \
            RX_EXPECT="$expected" RX_BATCH="$batch" RX_WAIT="$wait_mode" RX_MODE="$mode" \
            "$root/scripts/replay-netns.sh" "$file" "${args[@]}" 2>&1; then
            echo "FAILED $workload $wait_mode $batch"
            rc=1
        fi
    done
done
exit "$rc"
