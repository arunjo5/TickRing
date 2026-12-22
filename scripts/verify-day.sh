#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

if (( $# > 2 )) || [[ $# -ge 1 && $1 != --network ]] || [[ $# == 2 && $2 != --gso ]]; then
    echo "usage: $0 [--network [--gso]]" >&2
    exit 2
fi

build=${BUILD_DIR:-build}
cmake -S . -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build "$build"
ctest --test-dir "$build" --output-on-failure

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

# With --network, keep the exact verified bytes for the sender and checker.
# pipefail also catches a gzip CRC failure after the final ITCH record.
if [[ ${1:-} == --network ]]; then
    work=$(mktemp -d "$build/day.XXXXXX")
    trap 'rm -rf "$work"' EXIT
    gzip -dc "$file" | tee "$work/day.itch" | "$build/itch-verify" | tee "$build/12302019.txt"
else
    gzip -dc "$file" | "$build/itch-verify" | tee "$build/12302019.txt"
fi
diff -u results/12302019.txt "$build/12302019.txt"

if [[ ${1:-} == --network ]]; then
    extra=("${@:2}")
    run_network() {
        sudo env BUILD_DIR="$build" TX_CPU="${TX_CPU:-}" RX_CPU="${RX_CPU:-}" \
            ./scripts/replay-netns.sh "$@" "${extra[@]}"
    }
    run_network "$work/day.itch" --rate 5000000 | tee "$build/network-day.txt"
    # The busiest whole exchange second in this pinned sample starts at 16:00:00.
    dd if="$work/day.itch" of="$work/close.itch" bs=1M skip=8181969927B count=22354929B status=none
    sha256sum --check - <<< "3ad10fe1663547a193ad8d0e3e275ff2c5d9f349703133f3a3bf9a7ac0dda95e  $work/close.itch"
    run_network "$work/close.itch" --speed 1 | tee "$build/network-close.txt"
fi
