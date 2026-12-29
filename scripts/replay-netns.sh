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
path=${RX_PATH:-udp}
profile=${TICKRING_PROFILE:-}
if [[ -n $profile ]]; then
    if [[ $mode != throughput || ! $profile =~ ^(kernellens|perf)$ ]]; then
        echo "profiling requires a dedicated throughput run" >&2
        exit 2
    fi
    echo "unscored_profile $profile"
fi
nic=listen
if [[ -n ${NAPI_CPU:-} ]]; then
    if [[ ! $NAPI_CPU =~ ^[0-9]+$ || $mode != latency || $path == udp || ${XDP_MODE:-native} != native ]]; then
        echo "NAPI_CPU requires a CPU number and a paired native XDP latency run" >&2
        exit 2
    fi
    # The veth NAPI thread name must identify this run, even for concurrent tests.
    nic="r$$"
fi
if [[ -n ${MAX_LATE_PPM:-} && ! $MAX_LATE_PPM =~ ^([0-9]{1,6}|1000000)$ ]]; then
    echo "MAX_LATE_PPM must be in 0..1000000" >&2
    exit 2
fi
if [[ $mode == check ]]; then
    [[ $path == udp ]] || { echo "set RX_MODE for the XDP receiver" >&2; exit 2; }
    rx_args=("$build/mold-check" "$file")
    common+=("${limit[@]}")
else
    case $path in
        udp) rx_args=("$build/udp-recv") ;;
        xdp|pass)
            rx_args=("$build/xdp-recv" "$nic")
            common+=(--xdp-mode "${XDP_MODE:-native}")
            if [[ $path == pass ]]; then
                common+=(--udp)
            else
                common+=(--bind "${XDP_BIND:-copy}")
                if [[ -n ${XDP_RING:-} ]]; then common+=(--ring-size "$XDP_RING"); fi
            fi ;;
        *) echo "unknown RX_PATH: $path" >&2; exit 2 ;;
    esac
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
tracer=
checker=
sender_pid=
# Invoked by the EXIT trap.
# shellcheck disable=SC2317
cleanup() {
    if [[ -n ${sender_pid:-} ]]; then
        kill "$sender_pid" 2>/dev/null || true
        wait "$sender_pid" 2>/dev/null || true
    fi
    if [[ -n ${tracer:-} ]]; then
        kill "$tracer" 2>/dev/null || true
        wait "$tracer" 2>/dev/null || true
    fi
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
ip -n "$tx" link add feed type veth peer name "$nic" netns "$rx"
ip -n "$tx" addr add 192.0.2.1/30 dev feed
ip -n "$rx" addr add 192.0.2.2/30 dev "$nic"
ip -n "$tx" link set feed up
ip -n "$rx" link set "$nic" up
# AF_XDP sees frame bytes only. Complete UDP checksums before veth delivery
# for both sides of the instrumented comparison.
if [[ $path != udp || ${TX_CHECKSUM:-} == software ]]; then
    for arg in "${args[@]}"; do
        if [[ $arg == --gso ]]; then
            echo "UDP segmentation requires checksum offload, disabled for XDP on veth" >&2
            exit 2
        fi
    done
    ip netns exec "$tx" ethtool -K feed tx off >/dev/null
    echo "tx_checksum software"
fi

group=239.192.0.1
port=18000
sender=()
receiver=()
if [[ -n ${TX_CPU:-} ]]; then sender=(taskset -c "$TX_CPU"); fi
if [[ -n ${RX_CPU:-} ]]; then receiver=(taskset -c "$RX_CPU"); fi
echo "Linux $(uname -rm), veth multicast, TX_CPU=${TX_CPU:-any} RX_CPU=${RX_CPU:-any}"
echo "source $file, replay $*, receiver $mode, path $path"
# Inspect the input before the receiver's idle timeout starts. Only the
# controller holds the write end, so its exit also cancels a waiting sender.
mkfifo "$tmp/start"
ip netns exec "$tx" "${sender[@]}" "$build/itch-replay" "$file" "$group" "$port" \
    --interface 192.0.2.1 --wait-start "$@" >"$tmp/send" <"$tmp/start" &
sender_pid=$!
exec {start_fd}>"$tmp/start"
until grep -qx prepared "$tmp/send"; do
    if ! kill -0 "$sender_pid" 2>/dev/null; then wait "$sender_pid" || true; sender_pid=; exit 1; fi
    sleep 0.02
done
ip netns exec "$rx" "${receiver[@]}" "${rx_args[@]}" "$group" "$port" \
    --interface 192.0.2.2 "${common[@]}" >"$tmp/check" {start_fd}>&- &
checker=$!
until grep -q '^ready ' "$tmp/check"; do
    if ! kill -0 "$checker" 2>/dev/null; then wait "$checker" || true; checker=; exit 1; fi
    sleep 0.02
done
if [[ -n ${NAPI_CPU:-} ]]; then
    # Native XDP on veth creates the NAPI context at attachment. Move its
    # work off the sender only after the receiver has signalled readiness.
    ip netns exec "$rx" tee "/sys/class/net/$nic/threaded" <<<1 >/dev/null
    thread=$(pgrep -x "napi/$nic-[0-9]+" || true)
    if [[ ! $thread =~ ^[0-9]+$ ]]; then
        echo "expected one NAPI thread for $nic" >&2
        exit 1
    fi
    taskset -pc "$NAPI_CPU" "$thread"
    echo "napi_cpu $NAPI_CPU"
fi
if [[ $profile == kernellens ]]; then
    # Both ip netns exec and taskset must have exec'd the receiver in place.
    [[ /proc/$checker/exe -ef ${rx_args[0]} ]] || { echo "unexpected receiver PID" >&2; exit 1; }
    echo "receiver_pid $checker"
    "${KERNELLENS:?}" --pid "$checker" --duration 0 --no-metrics \
        --json-output "${TRACE_PREFIX:?}.jsonl" >"$TRACE_PREFIX.out" 2>"$TRACE_PREFIX.err" {start_fd}>&- &
    tracer=$!
    deadline=$((SECONDS + 15))
    until grep -qs "^READY pid=$checker " "$TRACE_PREFIX.err"; do
        if ! kill -0 "$tracer" 2>/dev/null || (( SECONDS >= deadline )); then
            echo "KernelLens failed to attach, see $TRACE_PREFIX.err" >&2
            exit 1
        fi
        sleep 0.02
    done
fi
kill -0 "$checker" 2>/dev/null || { echo "receiver exited before replay" >&2; exit 1; }
echo '[sender]'
echo go >&"$start_fd"
exec {start_fd}>&-
rc=0
wait "$sender_pid" || rc=$?
sender_pid=
cat "$tmp/send"
wait "$checker" || rc=$?
checker=
if [[ $profile == kernellens ]]; then
    # SIGTERM detaches the probes and flushes a final cumulative snapshot.
    kill -TERM "$tracer" || rc=1
    wait "$tracer" || rc=1
    tracer=
fi
if [[ $mode == check ]]; then echo '[checker]'; else echo "[$mode]"; fi
cat "$tmp/check"
ip netns exec "$rx" grep '^Udp:' /proc/net/snmp
# Message numbering can't expose a dropped heartbeat or a single lost copy
# of the end marker. Here we have both endpoints, so reconcile them too.
totals() {
    grep -E '^(messages|data_packets|heartbeats|end_markers) ' "$1"
}
diff -u <(totals "$tmp/send") <(totals "$tmp/check") >&2 || rc=1
if [[ -n ${NAPI_CPU:-} ]]; then
    awk -v cpu="$NAPI_CPU" '
        $1 == "xdp_matched" { all = $2 }
        $1 == "xdp_matched_cpu_" cpu { here = $2 }
        END { exit !(all && here == all) }
    ' "$tmp/check" || { echo "XDP executed outside the requested NAPI CPU" >&2; rc=1; }
fi
# Delivery and schedule fidelity are separate checks. Keep the raw counters
# on misses, but return failure when a requested pacing budget is exceeded.
if [[ -n ${MAX_LATE_PPM:-} ]]; then
    awk -v limit="$MAX_LATE_PPM" '
        $1 == "data_packets" { packets = $2 }
        $1 == "sender_late_over_100us" { late = $2; paced = 1 }
        END {
            ok = paced && packets && (late * 1000000 <= packets * limit)
            print "max_late_ppm", limit
            print "pacing_valid", ok
            exit !ok
        }
    ' "$tmp/send" || { echo "missing or excessive sender lateness" >&2; rc=1; }
fi
# The namespace endpoints share a monotonic clock. Count any backlog
# remaining after the last send in the completed throughput measurement.
if [[ $mode == throughput && $rc == 0 && -z $profile ]]; then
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
