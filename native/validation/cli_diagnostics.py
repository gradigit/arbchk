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

    # A command that prints JSON reports a failure as JSON: one printable line that holds the
    # message itself, a stable code, and where there is one a hint and the help to read.
    def failure(code, *args, status=2):
        result = run(*args)
        assert result.returncode == status and not result.stdout, result
        assert result.stderr.endswith(b"\n"), result.stderr
        assert all(0x20 <= byte <= 0x7E for byte in result.stderr[:-1]), result.stderr
        document = json.loads(result.stderr)
        assert list(document) == ["error"] and document["error"]["code"] == code, document
        assert set(document["error"]) <= {"code", "message", "hint", "command", "help"}, document
        return document["error"]

    error = failure("unknown_option", "evidence", "summary", root / "unused", "--option" + controls, "value")
    assert error["message"] == "unexpected option: --option" + controls, error
    assert error["command"] == "evidence summary" and error["help"] == "arb-check evidence summary --help", error
    error = failure("unknown_command", "evidence", "sumary", root / "unused")
    assert error["hint"].startswith("Did you mean summary? Choose summary, detail"), error
    assert error["help"] == "arb-check evidence --help", error
    error = failure("failed", "evidence", "summary", root / "missing.ndjson", status=1)
    assert "No such file" in error["message"] and "help" not in error, error
    table = run("evidence", "export", root / "missing.ndjson")
    assert table.returncode == 1 and table.stderr.startswith(b"arb-check: ") and not table.stdout, table

    error = failure("unknown_option", "scan", "BTC", "--sizee", "1", "--json")
    assert error == {"code": "unknown_option", "message": "unexpected option: --sizee",
                     "hint": "Did you mean --size?", "command": "scan", "help": "arb-check scan --help"}, error
    assert failure("unknown_option", "scan", "BTC", "--sizee", "1", "--brief") == error
    error = failure("invalid_value", "scan", "BTC", "--size", "abc", "--json")
    assert error["message"] == "--size expects a decimal number, got abc", error
    error = failure("unknown_venue", "scan", "BTC", "--venues", "krakn", "--json")
    assert error["hint"].startswith("Did you mean kraken?") and "help" not in error, error
    error = failure("market_data_disabled", "routes", "BTC")
    assert error["message"] == "market data access disabled" and "ARBCHK_MARKET_DATA=1" in error["hint"], error
    assert failure("market_data_disabled", "quotes", "BTC", "--json")["command"] == "quotes"
    assert failure("missing_argument", "routes", "BTC", "--decision")["message"] == "--decision requires --budget"
    assert failure("missing_value", "venues", "--json", "--limit")["hint"] == "--limit takes N."
    assert failure("duplicate_option", "venues", "--json", "--limit", "1", "--limit", "2")
    assert failure("invalid_value", "venues", "--json", "--limit", "0")
    assert failure("unknown_preset", "venues", "--json", "--preset", "everything")["hint"] == \
        "Choose default, live, korea or all."
    assert failure("unknown_schema", "schema", "nosuch")["hint"].startswith("`schema --list` prints the names")

    # The same failures as a sentence when the command prints text.
    reject(b"arb-check: unexpected option: --sizee. Did you mean --size? See `arb-check scan --help`.\n",
           "scan", "BTC", "--sizee", "1")
    reject(b"arb-check: unknown command: scna. Did you mean `scan`? See `arb-check --help`.\n", "scna", "BTC")
    reject(b"arb-check: scan needs ASSET. Usage: arb-check scan ASSET", "scan")
    reject(b"arb-check: unexpected argument: ETH. Usage: arb-check scan ASSET", "scan", "BTC", "ETH")
    reject(b"arb-check: unknown venue ID: krakn. Did you mean kraken? `venues` lists the adapter IDs.\n",
           "scan", "BTC", "--venues", "krakn")
    reject(b"arb-check: market data access disabled. This command contacts exchanges.", "scan", "BTC")
    reject(b"arb-check: market data access disabled.", "serve")
    reject(b"unexpected option: --sock.", "serve", "--sock", "x")
    reject(b"notices takes no options.", "notices", "--json")
    reject(b"--volume expects a decimal number, got x.", "fees", "--volume", "x")
    reject(b"unexpected option: --fee-group", "carry", "BTC", "--fee-group", "kraken=vip")
    # A fee group is taken by every command that prices with a fee profile, and checked against it.
    profile = root / "fees.json"
    profile.write_text(json.dumps({"venue_fee_bps": {"kraken": {
        "taker_bps": "26", "groups": {"vip": {"taker_bps": "8", "maker_bps": "2"}}}}}), encoding="utf-8")
    profile.chmod(0o600)
    for command in ("scan", "routes", "premium", "quotes", "live"):
        reject(b"market data access disabled", command, "BTC", "--venues", "kraken,coinbase",
               "--fee-profile", profile, "--fee-group", "kraken=vip")
        reject(b"nosuch", command, "BTC", "--venues", "kraken,coinbase",
               "--fee-profile", profile, "--fee-group", "kraken=nosuch")

    # Help: a short index, one command in full, everything, and the same as data.
    def printed(*args):
        result = run(*args)
        assert result.returncode == 0 and not result.stderr and result.stdout.endswith(b"\n"), result
        return result.stdout.decode("ascii")

    index = printed("--help")
    assert index == printed() == printed("help") == printed("-h") and len(index) < 4096, len(index)
    assert "\n  scan ASSET " in index and "arb-check COMMAND --help" in index and "--max-skew" not in index
    scan = printed("scan", "--help")
    assert scan == printed("help", "scan") == printed("scan", "BTC", "--help") == printed("scan", "-h")
    assert scan.startswith("arb-check scan: ") and "\n  --brief " in scan and "ARBCHK_MARKET_DATA=1" in scan
    assert "--budget" not in scan and "--budget" in printed("routes", "--help")
    assert "evidence walk FILE" in printed("evidence", "--help")
    assert printed("evidence", "walk", "--help").startswith("Usage: arb-check evidence walk FILE")
    assert "connects to it" in printed("serve", "--help") and "stdin and stdout" in printed("mcp", "--help")
    everything = printed("help", "--all")
    for line in ("arb-check live ASSET", "arb-check tui [ASSET]", "arb-check evidence summary FILE"):
        assert line in everything, line
    described = json.loads(printed("help", "--json"))
    names = {command["name"] for command in described["commands"]}
    assert {"scan", "routes", "screen", "quotes", "evidence", "pnl", "mcp", "serve"} <= names, names
    assert "unknown_option" in described["error_codes"] and set(described["exit_status"]) == {"0", "1", "2"}
    for command in described["commands"]:
        assert printed(command["name"], "--help").startswith("arb-check " + command["name"] + ": ")
    reject(b"unknown command: nosuch", "help", "nosuch")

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
