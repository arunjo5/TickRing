#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

paths=(udp)
checksum=default
cmake_args=()
benchmark=()
if [[ ${1:-} == --benchmark && $# -ge 2 ]]; then
    benchmark=("${@:2}")
    set -- --both
fi
if [[ $# == 1 && ( $1 == --xdp || $1 == --both ) ]]; then
    paths=(xdp)
    if [[ $1 == --both ]]; then paths=(udp xdp); checksum=software; fi
    cmake_args=(-DTICKRING_XDP=ON)
elif (( $# > 2 )) || [[ $# -ge 1 && $1 != --network && $1 != --udp ]] || [[ $# == 2 && $2 != --gso ]]; then
    echo "usage: $0 [--network [--gso] | --udp [--gso] | --xdp | --both | --benchmark NEW_DIR [options]]" >&2
    exit 2
fi

build=${BUILD_DIR:-build}
cmake -S . -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON "${cmake_args[@]}"
cmake --build "$build"
ctest --test-dir "$build" --output-on-failure
if [[ ${1:-} == --both ]]; then sudo python3 tests/xdp_test.py "$build"; fi

name=12302019.NASDAQ_ITCH50.gz
file="data/$name"
# Fingerprint of the compressed sample used to generate results/12302019.txt.
sha256=ef03df46a27e6bda4dead017f84c2e3979df7211f02c7868b51d53fceb99c689

if [[ ! -f "$file" ]]; then
    mkdir -p data
    part=$(mktemp "$file.XXXXXX")
    trap 'rm -f "$part"' EXIT
    curl --fail --location --show-error --retry 3 \
        "https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/$name" -o "$part"
    sha256sum --check - <<< "$sha256  $part"
    mv "$part" "$file"
    trap - EXIT
else
    sha256sum --check - <<< "$sha256  $file"
fi

# Both network tests replay the exact verified bytes.
# pipefail also catches a gzip CRC failure after the final ITCH record.
if (( $# )); then
    work=$(mktemp -d "$build/day.XXXXXX")
    trap 'rm -rf "$work"' EXIT
    gzip -dc "$file" | tee "$work/day.itch" | "$build/itch-verify" | tee "$build/12302019.txt"
else
    gzip -dc "$file" | "$build/itch-verify" | tee "$build/12302019.txt"
fi
diff -u results/12302019.txt "$build/12302019.txt"

if (( $# )); then
    extra=("${@:2}")
    run_network() {
        local label=$1 mode=$2 expected=$3 rcvbuf=
        if [[ $path == udp ]]; then rcvbuf=${RX_RCVBUF:-}; fi
        sudo env BUILD_DIR="$build" TX_CPU="${TX_CPU:-}" RX_CPU="${RX_CPU:-}" \
            RX_PATH="$path" TX_CHECKSUM="$checksum" RX_MODE="$mode" RX_EXPECT="$expected" \
            XDP_MODE="${XDP_MODE:-native}" XDP_BIND="${XDP_BIND:-copy}" XDP_RING="${XDP_RING:-}" \
            RX_RCVBUF="$rcvbuf" \
            RX_WAIT="${RX_WAIT:-}" RX_BATCH="${RX_BATCH:-}" \
            ./scripts/replay-netns.sh "$work/$label.itch" "${@:4}" "${extra[@]}" | tee "$build/$name-$label.txt"
        if [[ $mode == verify ]]; then
            grep -qx "reference_messages $expected" "$build/$name-$label.txt"
            grep -qx "matched_prefix_bytes $(stat -c%s "$work/$label.itch")" "$build/$name-$label.txt"
        fi
    }
    # The busiest whole exchange second in this pinned sample starts at 16:00:00.
    dd if="$work/day.itch" of="$work/close.itch" bs=1M skip=8181969927B count=22354929B status=none
    sha256sum --check - <<< "3ad10fe1663547a193ad8d0e3e275ff2c5d9f349703133f3a3bf9a7ac0dda95e  $work/close.itch"

    for path in "${paths[@]}"; do
        name=$path
        if [[ $1 == --network ]]; then
            name=network
            run_network day check 268744780 --rate 5000000
            run_network close check 1013496 --speed 1
            continue
        fi
        run_network day verify 268744780 --rate 5000000
        diff -u <(tail -n +4 results/12302019.txt) <(sed -n 's/^type_//p' "$build/$name-day.txt")
        if [[ $1 == --both ]]; then
            run_network close verify 1013496 --speed 1
        else
            run_network close latency 1013496 --speed 1
        fi
    done
    if [[ $1 == --both ]]; then
        for label in day close; do
            fields='^(type_.|reference_messages|matched_prefix_bytes|messages|data_packets) '
            diff -u <(grep -E "$fields" "$build/udp-$label.txt") <(grep -E "$fields" "$build/xdp-$label.txt")
        done
        echo "UDP and AF_XDP matched the reference for the full day and closing burst"
        if (( ${#benchmark[@]} )); then
            python3 bench/compare.py "$work/day.itch" "${benchmark[@]}" --build "$build"
        fi
    fi
fi
