#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
export LC_ALL=C
: "${CPU:?}"
cmake --build build --target hot-path
sha256sum build/hot-path
uname -srm
git rev-parse HEAD
lscpu | grep -e '^Model name:' -e '^Thread(s) per core:'
echo CPU "$CPU" governor "$(cat "/sys/devices/system/cpu/cpu$CPU/cpufreq/scaling_governor" 2>/dev/null || echo unknown)"
dd if=build/day.itch of=build/open.itch bs=1M skip=226690229B count=19832900B status=none
dd if=build/day.itch of=build/close.itch bs=1M skip=8181969927B count=22354929B status=none
echo 'mode messages passes wall_ns wall_ns_per_message major_faults thread_ns_per_message'
for slice in open close;do
  echo "# $slice"
  for trial in 1 2 3;do
    for path in handle clock clock handle;do
      taskset -c "$CPU" build/hot-path build/$slice.itch "$path-timed" 6
    done
  done
done
echo '# full day'
taskset -c "$CPU" build/hot-path build/day.itch handle-packed 3
