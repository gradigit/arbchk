#!/usr/bin/env python3
"""Check captured CLI diagnostics with local inputs and no exchange requests."""

import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path


def exercise(root):
    def run(*args):
        return subprocess.run(["./arb-check", *args], capture_output=True, timeout=8)

    def reject(expected, *args):
        result = run(*args)
        assert result.returncode == 2 and not result.stdout, result
        assert expected in result.stderr, result.stderr
        assert result.stderr.endswith(b"\n"), result.stderr
        assert all(0x20 <= byte <= 0x7E for byte in result.stderr[:-1]), result.stderr

    allowlist = root / "allowlist.json"
    allow_args = ("venues", "--json", "--allowlist", allowlist)
    allowlist.write_text(json.dumps(["kraken", "coinex-futures"]), encoding="utf-8")
    result = run(*allow_args)
    assert result.returncode == 0 and not result.stderr, result
    assert {row["id"] for row in json.loads(result.stdout)["venues"]} == {"kraken", "coinex-futures"}

    allowlist.write_text("[]", encoding="utf-8")
    reject(b"allowlist must be a nonempty JSON array", *allow_args)
    allowlist.write_text(json.dumps(["kraken", 1]), encoding="utf-8")
    reject(b"allowlist entries must be venue ID strings", *allow_args)
    allowlist.write_text(json.dumps(["unknown-venue"]), encoding="utf-8")
    reject(b"unknown venue ID: unknown-venue", *allow_args)

    controls = "\x1b\r\n\t\x7f\u009b"
    for invalid in ("kraken" + controls, "kraken\0suffix", "kraken/spot", ""):
        allowlist.write_text(json.dumps([invalid]), encoding="utf-8")
        reject(b"invalid venue ID", *allow_args)
    reject(b"invalid venue ID", "scan", "BTC", "--venues", "kraken" + controls)

    escaped = b"\\x1b\\x0d\\x0a\\x09\\x7f\\xc2\\x9b"
    reject(b"unknown command: command" + escaped, "command" + controls, "BTC")
    reject(b"unexpected option: --option" + escaped, "venues", "--option" + controls)
    reject(b"unknown preset: preset" + escaped, "venues", "--preset", "preset" + controls)
    reject(b"missing-" + escaped + b"\\x9d.json", "venues", "--allowlist",
           root / ("missing-" + controls + os.fsdecode(b"\x9d") + ".json"))
    reject(b"unexpected option --option" + escaped, "evidence", "summary", root / "unused",
           "--option" + controls, "value")

    summary = run("coverage", "--summary-only", "--json")
    assert summary.returncode == 0 and "venues" not in json.loads(summary.stdout), summary
    text = run("coverage", "--summary-only")
    assert text.returncode == 0 and b"Operator\tAdapter" not in text.stdout, text

    empty = run("gaps", "--state-dir", root / "missing-state", "--json")
    assert empty.returncode == 0 and json.loads(empty.stdout)["runs"] == [], empty
    run_dir = root / "state" / "arbchk" / "research" / "run-1"
    run_dir.mkdir(parents=True)
    (run_dir / "run.json").write_text(json.dumps({"asset": "BTC", "as_of_ms": 1, "missing_records": 2}))
    found = run("gaps", "--state-dir", root / "state", "--json")
    assert found.returncode == 0 and json.loads(found.stdout)["runs"][0]["missing_records"] == 2, found


if __name__ == "__main__":
    if sys.argv[1:] != ["--offline"]:
        raise SystemExit("Run cli-diagnostics through CTest in a trusted build directory.")
    with tempfile.TemporaryDirectory() as directory:
        exercise(Path(directory))
