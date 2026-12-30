#!/usr/bin/env python3
"""Recompute the Dallas scores from archived logs without privileges or a NIC."""
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.dont_write_bytecode = True
sys.path.insert(0, str(HERE.parents[1] / "bench"))
from evidence import check


if __name__ == "__main__":
    for sweep in ("paired", "refined", "fixed"):
        check(HERE, sweep)
