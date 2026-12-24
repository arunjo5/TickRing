#!/usr/bin/env bash
# Exercise multicast across a private virtual Ethernet link. Linux only.
set -euo pipefail
if (( EUID != 0 || $# == 0 )); then
    echo "usage: sudo BUILD_DIR=build $0 FILE [--rate N | --speed X | --max] [--batch N] [--payload N] [--limit N] [--session ID] [--gso]" >&2
    exit 2
fi
file=$1
shift
build=${BUILD_DIR:-build}
[[ -x $build/itch-replay && -r $file ]] || {
    echo "missing replay binaries or uncompressed input" >&2
    exit 2
}
if (( $# == 0 )); then set -- --rate 5000000; fi
common=()
limit=()
args=("$@")
for ((i = 0; i < $#; ++i)); do
    case ${args[i]} in
        --limit)
            limit=(--limit "${args[i+1]:?missing limit}")
            ((i += 1)) ;;
        --session)
            common+=("${args[i]}" "${args[i+1]:?missing option value}")
            ((i += 1)) ;;
        --rate|--speed|--batch|--payload) ((i += 1)) ;;
        --max|--gso) ;;
        *) echo "unexpected option ${args[i]}" >&2; exit 2 ;;
    esac
done

# Stage 2 checks the wire against the file. Stage 3 decodes the feed
# without access to the reference except in the explicit verification run.
mode=${RX_MODE:-check}
if [[ $mode == check ]]; then
    rx_args=("$build/mold-check" "$file")
    common+=("${limit[@]}")
else
    rx_args=("$build/udp-recv")
    common+=(--expect "${RX_EXPECT:?set RX_EXPECT to the replay message count}")
    if [[ -n ${RX_BATCH:-} ]]; then common+=(--batch "$RX_BATCH"); fi
    if [[ -n ${RX_WAIT:-} ]]; then common+=(--wait "$RX_WAIT"); fi
    if [[ -n ${RX_RCVBUF:-} ]]; then common+=(--rcvbuf "$RX_RCVBUF"); fi
    case $mode in
        verify) common+=(--verify "$file") ;;
        latency) common+=(--latency) ;;
        throughput) ;;
        *) echo "unknown RX_MODE: $mode" >&2; exit 2 ;;
    esac
fi
[[ -x ${rx_args[0]} ]] || { echo "missing receiver binary" >&2; exit 2; }

# Each invocation owns both namespaces. No route, interface or sysctl is
# changed in the host namespace.
tmp=$(mktemp -d)
tx="tickring-tx-$$"
rx="tickring-rx-$$"
# Invoked by the EXIT trap.
# shellcheck disable=SC2317
cleanup() {
    if [[ -n ${checker:-} ]]; then
        kill "$checker" 2>/dev/null || true
        wait "$checker" 2>/dev/null || true
    fi
    if [[ -e $tmp/rx ]]; then ip netns del "$rx" || true; fi
    if [[ -e $tmp/tx ]]; then ip netns del "$tx" || true; fi
    rm -rf "$tmp"
}
trap cleanup EXIT
ip netns add "$tx"
touch "$tmp/tx"
ip netns add "$rx"
touch "$tmp/rx"
ip -n "$tx" link add feed type veth peer name listen netns "$rx"
ip -n "$tx" addr add 192.0.2.1/30 dev feed
ip -n "$rx" addr add 192.0.2.2/30 dev listen
ip -n "$tx" link set feed up
ip -n "$rx" link set listen up

group=239.192.0.1
port=18000
sender=()
receiver=()
if [[ -n ${TX_CPU:-} ]]; then sender=(taskset -c "$TX_CPU"); fi
if [[ -n ${RX_CPU:-} ]]; then receiver=(taskset -c "$RX_CPU"); fi
echo "Linux $(uname -rm), veth multicast, TX_CPU=${TX_CPU:-any} RX_CPU=${RX_CPU:-any}"
echo "source $file, replay $*, receiver $mode"
ip netns exec "$rx" "${receiver[@]}" "${rx_args[@]}" "$group" "$port" \
    --interface 192.0.2.2 "${common[@]}" >"$tmp/check" &
checker=$!
until grep -q '^ready ' "$tmp/check"; do
    if ! kill -0 "$checker" 2>/dev/null; then wait "$checker" || true; checker=; exit 1; fi
    sleep 0.02
done
echo '[sender]'
ip netns exec "$tx" "${sender[@]}" "$build/itch-replay" "$file" "$group" "$port" \
    --interface 192.0.2.1 "$@" | tee "$tmp/send"
rc=0
wait "$checker" || rc=$?
checker=
if [[ $mode == check ]]; then echo '[checker]'; else echo "[$mode]"; fi
cat "$tmp/check"
ip netns exec "$rx" grep '^Udp:' /proc/net/snmp
# Message numbering can't expose a dropped heartbeat or a single lost copy
# of the end marker. Here we have both endpoints, so reconcile them too.
totals() {
    grep -E '^(messages|data_packets|heartbeats|end_markers) ' "$1"
}
diff -u <(totals "$tmp/send") <(totals "$tmp/check") || rc=1
# The namespace endpoints share a monotonic clock. Count any backlog
# remaining after the last send in the completed throughput measurement.
if [[ $mode == throughput && $rc == 0 ]]; then
    awk '
        $1 == "messages" { count = $2 }
        $1 == "send_start_ns" { start = $2 }
        $1 == "elapsed_ns" { tx = $2 }
        $1 == "last_decode_batch_ns" { finish = $2 }
        END {
            if (!count || !start || !tx || finish < start) exit 1
            span = (finish - start > tx) ? finish - start : tx
            printf "drain_ns %.0f\ncompleted_messages_per_second %.6f\n", span - tx, count * 1e9 / span
        }
    ' "$tmp/send" "$tmp/check"
fi
exit "$rc"
