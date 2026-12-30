"""Validate unscored, packet-weighted arrival diagnostics from the receiver."""


def check_ingress(text, rx, packets):
    if type(packets) is not int or packets <= 0:
        raise ValueError("expected a positive data packet count")
    if (rx.get("unscored_profile", "ingress") != "ingress" or
            type(rx.get("ingress_samples")) is not int or rx["ingress_samples"] != packets or
            type(rx.get("ingress_errors")) is not int or rx["ingress_errors"] != 0):
        raise ValueError("missing or invalid ingress counters")

    required = {"unscored_profile": "ingress", "ingress_samples": str(packets), "ingress_errors": "0"}
    seen = set()
    previous = -1
    planned = observed = peak_planned = peak_observed = max_gap = difference = 0
    for line in text.splitlines():
        parts = line.split()
        if not parts:
            continue
        key = parts[0]
        if key in required:
            if key in seen or parts[1:] != [required[key]]:
                raise ValueError(f"invalid or duplicate {key}")
            seen.add(key)
        elif key.startswith("ingress_bin"):
            if (key != "ingress_bin_ms" or len(parts) != 4 or
                    not all(s.isascii() and s.isdecimal() for s in parts[1:])):
                raise ValueError("malformed ingress bin")
            index, expected, arrivals = map(int, parts[1:])
            if previous < 0 and (index != 0 or not expected or not arrivals):
                raise ValueError("missing first ingress epoch")
            if not previous < index < 120_000 or not (expected or arrivals):
                raise ValueError("invalid sparse ingress bin")
            previous = index
            planned += expected
            observed += arrivals
            peak_planned = max(peak_planned, expected)
            peak_observed = max(peak_observed, arrivals)
            max_gap = max(max_gap, abs(planned - observed))
            difference += abs(expected - arrivals)

    if seen != required.keys() or planned != packets or observed != packets:
        raise ValueError("incomplete ingress report or packet count mismatch")
    # With equal totals each displaced packet contributes once to each side
    # of the histogram difference. Opposite shifts can cancel in one bin.
    return dict(peak_planned_packets_per_ms=peak_planned, peak_observed_packets_per_ms=peak_observed,
                max_cumulative_gap_packets=max_gap, shifted_packets=difference // 2)
