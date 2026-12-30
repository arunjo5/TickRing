"""Collect both endpoints' counters before XDP teardown. No scores."""
import json
import subprocess
import sys
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, "bench")
import compare as c
from link import Link


class Observe(Link):
    def tx(self, *cmd):
        return super().tx("env", "TICKRING_OBSERVE_DEVICE=" + self.tx_device, *cmd)

    def rx(self, *cmd):
        return super().rx("env", "TICKRING_OBSERVE_DEVICE=" + self.rx_device, *cmd)

    def ensure_coalescing(self, side):
        report = super().ensure_coalescing(side)
        before = self.args.output / f"{self.trial}-{side}-before.txt"
        if not before.exists():
            call, device = (self.tx, self.tx_device) if side == "tx" else (self.rx, self.rx_device)
            before.write_bytes(subprocess.check_output(call("ethtool", "-S", device), timeout=10))
        return report


def main():
    args = c.options()
    link = Observe(args)
    link.build = link.build / "observer"
    hosts = link.inspect()
    hashes = link.hashes()
    if args.lab or hashes["day"] != c.DAY_SHA256 or set(link.restore_coalescing) != {"tx", "rx"}:
        sys.exit("need both physical ports, fixed coalescing and the reference day")
    args.output.mkdir()
    method = dict(unscored=True, args=vars(args), endpoints=hosts, tx_sha256=hashes, bind=link.bind,
                  rx_sha256=c.digest(args.build / "xdp-recv"))
    (args.output / "setup.json").write_text(json.dumps(method, default=str, indent=2))
    for k in ("open", "close"):
        for path in c.PATHS:
            link.trial = f"{k}-{path}"
            case = c.Workload(k, c.SLICES[k][2])
            proc = link.run(case, path, c.SLICES[k][0])
            out = args.output / link.trial
            out.with_suffix(".err").write_text(proc.stderr)
            data = proc.stdout
            for side in ("tx", "rx"):
                left, right = data.split("[nic-before-detach]\n", 1)
                stats, rest = right.split("[nic-end]\n", 1)
                (args.output / f"{link.trial}-{side}-after.txt").write_text(stats)
                data = left + rest
            out.with_suffix(".log").write_text("unscored_profile counters\n" + data)
            row = c.assess(data, proc.returncode, case, path, False, args, link)
            out.with_suffix(".json").write_text(json.dumps(dict(unscored_profile="counters", **row), indent=2))
            print(k, path, row["issues"], flush=True)
    if link.inspect() != hosts:
        sys.exit("link changed during diagnostic")


if __name__ == "__main__":
    main()
