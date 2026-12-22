#!/usr/bin/env bash
set -euo pipefail
verify=$1

events() {
    local code
    for code in "$@"; do
        printf '\x00\x0cS\0\0\0\0\0\0\0\0\0\0%s' "$code"
    done
}

reject() {
    local error
    if error=$("$verify" 2>&1); then
        echo "accepted invalid stream, expected '$1'" >&2
        exit 1
    fi
    if [[ "$error" != *"$1"* ]]; then
        echo "expected '$1', got '$error'" >&2
        exit 1
    fi
}

result=$(events O S Q M E C | "$verify")
[[ "$result" == $'messages 6\nfile_bytes 84\nsystem_events OSQMEC\nS 6' ]]
# ITCH permits order deletes after End of System Hours, up to End of Messages.
result=$({ events O S Q M E; printf '\x00\x13D%018d' 1; events C; } | "$verify")
[[ "$result" == $'messages 7\nfile_bytes 105\nsystem_events OSQMEC\nD 1\nS 6' ]]

# At the 128 KiB boundary split either the next event's two-byte length
# (14 + 6239 * 21 + 38 = 131071) or the preceding Add Order's payload.
bulk_day() {
    events O
    printf '\x00\x13D%018d' "$@"
    printf '\x00\x24A%035d' 1
    events S Q M E C
}
result=$(bulk_day {1..6239} | "$verify")
[[ "$result" == $'messages 6246\nfile_bytes 131141\nsystem_events OSQMEC\nA 1\nD 6239\nS 6' ]]
result=$(bulk_day {1..6240} | "$verify")
[[ "$result" == $'messages 6247\nfile_bytes 131162\nsystem_events OSQMEC\nA 1\nD 6240\nS 6' ]]

reject 'incomplete system event sequence' </dev/null
events O S Q M E | reject 'record 6, byte 70: incomplete system event sequence'
events S O Q M E C | reject 'unexpected system event'
events O S Q M E C C | reject 'data after End of Messages'
printf '\x00\x0cW00000000001' | reject 'expected Start of Messages'
printf '\x00' | reject 'truncated length prefix'
printf '\x00\x00' | reject 'empty ITCH message'
printf '\x00\x01?' | reject 'unknown ITCH type'
printf '\x00\x01S' | reject 'wrong ITCH length'
{ events O; printf '\x00\x0cS'; } | reject 'record 2, byte 14: truncated ITCH payload'
