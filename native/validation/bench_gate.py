#!/usr/bin/env python3
"""Fail when an arb-bench case regresses past a generous latency ceiling.

The ceilings are intentionally far above observed values (worst case is
~12 ms p50, ~16 ms p99): this is a catastrophic-regression gate (hangs,
accidental O(n^2), allocator storms), not a performance target that would
flake on shared runners.
"""

import argparse
import json
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, help="path to arb-bench")
    parser.add_argument("--max-p50-us", type=float, default=50000)
    parser.add_argument("--max-p99-us", type=float, default=200000)
    args = parser.parse_args()
    try:
        result = subprocess.run([args.binary], capture_output=True, text=True, timeout=120)
    except (OSError, subprocess.TimeoutExpired) as error:
        raise SystemExit(f"cannot run arb-bench: {error}")
    if result.returncode:
        raise SystemExit(f"arb-bench exited {result.returncode}")
    try:
        cases = json.loads(result.stdout).get("cases") or []
    except json.JSONDecodeError:
        raise SystemExit("arb-bench did not emit JSON")
    if not cases:
        raise SystemExit("arb-bench reported no cases")
    slow = []
    for case in cases:
        print(f"{case['scenario']:<24} venues={case['venues']:<4} levels={case['levels_per_side']:<4} "
              f"p50={case['p50_us']:.1f}us p99={case['p99_us']:.1f}us")
        if case["p50_us"] > args.max_p50_us or case["p99_us"] > args.max_p99_us:
            slow.append(case)
    if slow:
        raise SystemExit(f"{len(slow)} benchmark case(s) exceeded the latency ceilings")
    return 0


if __name__ == "__main__":
    sys.exit(main())
