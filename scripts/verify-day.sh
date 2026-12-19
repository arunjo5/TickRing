#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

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

# pipefail also catches a gzip CRC failure after the final ITCH record.
gzip -dc "$file" | "$build/itch-verify" | tee "$build/12302019.txt"
diff -u results/12302019.txt "$build/12302019.txt"
