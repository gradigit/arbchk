"""Choose the executable that may contact exchanges during local live tests."""

import os
import shutil
import sys
from pathlib import Path


def live_test_binary(candidate=None):
    if os.environ.get("ARBCHK_MARKET_DATA") != "1":
        raise SystemExit("Live tests require ARBCHK_MARKET_DATA=1 after checking venue permissions.")
    if candidate is not None and str(candidate) == "arb-check" and not Path(candidate).is_file():
        candidate = shutil.which("arb-check")
    config = Path.home() / ".config/arbchk/live-test-binary"
    try:
        setting = config.read_text().strip()
    except FileNotFoundError:
        setting = None

    if setting is None:
        binary = Path(candidate or shutil.which("arb-check") or "build/arb-check").resolve()
    else:
        binary = Path(setting)
        if not binary.is_absolute():
            raise SystemExit(f"Expected an absolute executable path in {config}")
        if candidate is not None and Path(candidate).resolve() != binary.resolve():
            raise SystemExit(f"Local live tests require {binary}. Omit the binary argument to use it.")

    if not binary.is_file() or not os.access(binary, os.X_OK):
        raise SystemExit(f"Missing executable for live tests: {binary}")
    return binary


if __name__ == "__main__":
    print(live_test_binary(*sys.argv[1:]))
