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
[[ -x $build/itch-replay && -x $build/mold-check && -r $file ]] || {
    echo "missing replay binaries or uncompressed input" >&2
    exit 2
}
if (( $# == 0 )); then set -- --rate 5000000; fi
common=()
args=("$@")
for ((i = 0; i < $#; ++i)); do
    case ${args[i]} in
        --limit|--session)
            common+=("${args[i]}" "${args[i+1]:?missing option value}")
            ((i += 1)) ;;
        --rate|--speed|--batch|--payload) ((i += 1)) ;;
        --max|--gso) ;;
        *) echo "unexpected option ${args[i]}" >&2; exit 2 ;;
    esac
done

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
echo "source $file, replay $*"
ip netns exec "$rx" "${receiver[@]}" "$build/mold-check" "$file" "$group" "$port" \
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
echo '[checker]'
cat "$tmp/check"
ip netns exec "$rx" grep '^Udp:' /proc/net/snmp
# Message numbering can't expose a dropped heartbeat or a single lost copy
# of the end marker. Here we have both endpoints, so reconcile them too.
totals() {
    grep -E '^(messages|data_packets|heartbeats|end_markers) ' "$1"
}
diff -u <(totals "$tmp/send") <(totals "$tmp/check") || rc=1
exit "$rc"
