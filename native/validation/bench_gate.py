#!/usr/bin/env python3
"""Fail when an arb-bench case regresses past a generous latency ceiling.

The ceiling is intentionally far above observed values: this is a
catastrophic-regression gate (hangs, accidental O(n^2), allocator storms),
not a performance target that would flake on shared runners.
"""

import argparse
import json
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, help="path to arb-bench")
    parser.add_argument("--max-p50-us", type=float, default=5000)
    args = parser.parse_args()
    result = subprocess.run([args.binary], capture_output=True, text=True, timeout=120)
    if result.returncode:
        raise SystemExit(f"arb-bench exited {result.returncode}")
    report = json.loads(result.stdout)
    slow = []
    for case in report["cases"]:
        print(f"{case['scenario']:<24} venues={case['venues']:<4} levels={case['levels_per_side']:<4} "
              f"p50={case['p50_us']:.1f}us p99={case['p99_us']:.1f}us")
        if case["p50_us"] > args.max_p50_us:
            slow.append(case)
    if slow:
        raise SystemExit(f"{len(slow)} benchmark case(s) exceeded {args.max_p50_us} us at p50")
    return 0


if __name__ == "__main__":
    sys.exit(main())
