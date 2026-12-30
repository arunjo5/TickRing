#!/usr/bin/env bash
# Separate, unscored perf run on the receiver after full link verification.
# Use the same CPU placement, load and link file as in the measured run.
set -euo pipefail
umask 077
export LC_ALL=C PYTHONDONTWRITEBYTECODE=1
: "${TX_CPU:?}" "${RX_CPU:?}" "${IRQ_CPU:?}"
if [[ $# != 2 || ! -f $2 || ! -f build/day.itch || ! -f bench/link.py ]]; then
    echo "usage: TX_CPU=N RX_CPU=N IRQ_CPU=N $0 NEW_DIR LINK_JSON (run in repo root)" >&2
    exit 2
fi
[[ $IRQ_CPU =~ ^[0-9]+$ && $RX_CPU =~ ^[0-9]+$ && $TX_CPU =~ ^[0-9]+$ && $IRQ_CPU != "$RX_CPU" ]]
out=$1
link=$2
perf=${PERF:-perf}
"$perf" --version
mkdir -- "$out"
{
    echo "unscored_profile perf RX_CPU=$RX_CPU IRQ_CPU=$IRQ_CPU TX_CPU=$TX_CPU"
    echo "receiver-local CLOCK_MONOTONIC window, first to last decoded batch, irq CPU includes all tasks"
    "$perf" --version
    uname -rm
    git rev-parse HEAD
    sha256sum "$link" build/{udp-recv,xdp-recv,feed.bpf.o} bench/{compare,link}.py
} >"$out/method.txt"
"$perf" record -a -C "$RX_CPU,$IRQ_CPU" --clockid mono -F 997 -e cpu-clock -o "$out/physical.data" -- \
  python3 - build/day.itch "$out" --link "$link" --tx-cpu "$TX_CPU" --rx-cpu "$RX_CPU" \
  --rates "${RATE:-10000000}" --limit "${COUNT:-50000000}" --batch "${BATCH:-8}" --wait "${WAIT:-spin}" \
  --rcvbuf "${RCVBUF:-16777216}" --ring-size "${RING_SIZE:-16384}" <<'PY'
import json
import sys
from pathlib import Path
sys.path.insert(0, str(Path('bench').resolve()))
import compare as c
from link import Link
a = c.options()
link = Link(a)
hosts = link.inspect()
case = c.Workload('profile', a.limit, a.rates[0])
c.check_line_rate([c.Workload('day', c.DAY_COUNT, case.rate)], link.payload, hosts)
tx = link.hashes()
if tx['day'] != c.DAY_SHA256 or c.digest(a.day) != c.DAY_SHA256:
    sys.exit("incorrect day")
(a.output/'setup.json').write_text(json.dumps(dict(args=vars(a), hosts=hosts, tx=tx,
     queue=link.queue, bind=link.bind, payload=link.payload), default=str, indent=2)+'\n')
def ts(n):
    return f'{n//10**9}.{n%10**9:09d}'
for path in c.PATHS:
    link.snapshot(path+'-before')
    proc = link.run(case, path, 0)
    (a.output/(path+'.log')).write_text('unscored_profile perf\n'+proc.stdout)
    (a.output/(path+'.err')).write_text(proc.stderr)
    link.snapshot(path+'-after')
    # Assess loss, counters and sender pacing, but never feed profiling data to a score.
    row = c.assess(proc.stdout, proc.returncode, case, path, False, a, link)
    print(path, row, flush=True)
    (a.output/(path+'.json')).write_text(json.dumps(dict(unscored_profile='perf', **row), indent=2)+'\n')
    if row['issues']:
        print('Skipping report for rejected profile', path, file=sys.stderr)
        continue
    data = c.counters(proc.stdout.split('[throughput]\n')[1])
    start, stop = data['first_decode_batch_ns'], data['last_decode_batch_ns']
    (a.output/(path+'.window')).write_text(f'{ts(start)},{ts(stop)}\n')
if link.inspect() != hosts:
    sys.exit('link setup changed during profiles')
PY
ok=1
for path in udp xdp; do
    if [[ ! -s $out/$path.window ]]; then
        ok=0
        continue
    fi
    window=$(<"$out/$path.window")
    for scope in receiver irq; do
        filter=(-C "$IRQ_CPU")
        if [[ $scope == receiver ]]; then filter=(-C "$RX_CPU" --comms "$path-recv"); fi
        "$perf" report -i "$out/physical.data" --stdio --no-children --time "$window" \
           --percentage relative --percent-limit 0 -n "${filter[@]}" > "$out/$path-$scope.txt"
        grep -Eq '^[[:space:]]*[0-9.]+%' "$out/$path-$scope.txt" || ok=0
    done
done
[[ $ok == 1 ]]
