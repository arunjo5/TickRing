#!/usr/bin/env bash
# Run only after the full day and both binaries were verified by compare.py.
# All outputs here are unscored and retained outside compare.py's directories.
set -euo pipefail
cd "$(dirname "$0")/../.."
umask 077
export LC_ALL=C PYTHONDONTWRITEBYTECODE=1
out=${1:-build/tail}
mkdir -- "$out"
sysctl kernel.numa_balancing > "$out/numa.txt"
perf record -a -C 6,8 --clockid mono -e cpu-clock/period=1003009/ -e sched:sched_switch \
  -o "$out/tail.data" -- python3 - build/day.itch "$out" --link build/link.json \
  --tx-cpu 6 --rx-cpu 6 --latency paced --latency-rate 5000000 --limit "${COUNT:-268744780}" --rates <<'PY'
import json
import sys
sys.path.insert(0, 'bench')
import compare as c
from link import Link

a = c.options()
link = Link(a)
hosts = link.inspect()
case = c.Workload('paced', a.limit, a.latency_rate)
for path in c.PATHS:
    p = link.run(case, path, 0)
    (a.output / (path + '.log')).write_text("unscored_profile perf\n" + p.stdout)
    (a.output / (path + '.err')).write_text(p.stderr)
    r = c.assess(p.stdout, p.returncode, case, path, False, a, link)
    print('unscored', path, r, flush=True)
    (a.output / (path + '.check')).write_text(json.dumps(r) + '\n')
    if p.returncode or any(not i.startswith('sender ') for i in r['issues']):
        sys.exit('invalid receiver')
if hosts != link.inspect():
    sys.exit('link settings changed')
PY
perf evlist -v -i "$out/tail.data" > "$out/events.txt"
perf script -i "$out/tail.data" --ns 2>"$out/script.err" | gzip -1 > "$out/events.gz"
python3 - "$out" <<'PY'
import gzip
import json
import re
import sys
from pathlib import Path

root = Path(sys.argv[1])
for path in ('udp', 'xdp'):
    log = (root / (path + '.log')).read_text()
    fields = dict(re.findall(r'^([a-z0-9_]+) (\d+)$', log, re.M))
    start, end = (int(fields[k + '_decode_batch_ns']) for k in ('first', 'last'))
    ticks, irq_ticks, switches, traces, off = [], [], [], [], []
    away = None
    unpaired = 0
    pte_samples = ["elapsed_ns\tsymbol\n"]
    with gzip.open(root / 'events.gz', 'rt', errors='replace') as events:
        for line in events:
            m = re.search(r'\[(\d+)\]\s+(\d+)\.(\d+):', line)
            if not m:
                continue
            cpu = int(m[1])
            ts = int(m[2]) * 10**9 + int(m[3].ljust(9, '0'))
            if not start <= ts <= end:
                continue
            if 'cpu-clock' in line:
                if cpu == 8:
                    irq_ticks.append(ts)
                # Both latency arms run through xdp-recv, using either pass or redirect.
                if cpu == 6 and 'xdp-recv' in line[:m.start()]:
                    ticks.append(ts)
                    symbol = re.search(r'\b(change_pte_range|vm_normal_page)\b', line)
                    if symbol:
                        pte_samples.append(f'{ts - start}\t{symbol[1]}\n')
            if cpu != 6 or 'sched:sched_switch:' not in line:
                continue
            switches.append(line)
            left, sep, right = line.split('sched:sched_switch:', 1)[1].partition('==>')
            if not sep:
                unpaired += 1
                continue
            if 'xdp-recv' in left:
                unpaired += int(away is not None)
                away = ts
            if 'xdp-recv' in right:
                if away is None:
                    unpaired += 1
                else:
                    off.append((away, ts))
                away = None
    (root / (path + '.pte.tsv')).write_text(''.join(pte_samples))
    (root / (path + '.switches')).write_text(''.join(switches))
    if len(ticks) < 100:
        sys.exit("check perf script formatting and loss")
    gaps = [(a, b) for a, b in zip(ticks, ticks[1:]) if b - a > 2_500_000]
    lengths = [b - a for a, b in off]
    unpaired += int(away is not None)
    for a, b in gaps:
        overlap = sum(max(0, min(b, y) - max(a, x)) for x, y in off)
        traces.append([a, b, b - a, overlap, sum(a < t < b for t in irq_ticks)])
    summary = dict(
        unscored=True, path=path, first_ns=start, last_ns=end,
        receiver_ticks=len(ticks), cpu8_ticks=len(irq_ticks), cpu6_switches=len(switches),
        switch_pairs=len(off), unpaired=unpaired, max_off_ns=max(lengths, default=0),
        total_off_ns=sum(lengths), over_1ms_off=sum(x > 1_000_000 for x in lengths),
        receiver_tick_gaps_over_2500us=len(gaps),
        max_tick_gap_ns=max(b - a for a, b in zip(ticks, ticks[1:])),
        raw_p999_ns=int(fields['p999_ns']))
    print(summary)
    summary['gaps_start_end_duration_offcpu_ns_and_cpu8_tick_count'] = traces
    summary['receiver_off_intervals_ns'] = off
    (root / (path + '.diagnostic.json')).write_text(json.dumps(summary, indent=2) + '\n')
PY
cat "$out/script.err"
