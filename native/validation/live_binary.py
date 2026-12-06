"""Run live validation only from the operator's installed executable."""

import os
import pwd
import stat
import sys
from pathlib import Path


def account_home():
    # HOME, PATH and the working directory can all be supplied by a caller.
    return Path(pwd.getpwuid(os.getuid()).pw_dir)


def check_pin(config, binary):
    try:
        fd = os.open(config, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    except FileNotFoundError:
        return
    except OSError as error:
        raise SystemExit(f"Cannot open live-test pin: {config}") from error
    try:
        expected = os.fsencode(binary)
        if not stat.S_ISREG(os.fstat(fd).st_mode) or os.read(fd, len(expected) + 2) not in (
            expected, expected + b"\n"
        ):
            raise SystemExit(f"Local live tests require {binary}. Check {config}.")
    finally:
        os.close(fd)


def live_test_binary(candidate=None):
    if os.environ.get("ARBCHK_MARKET_DATA") != "1":
        raise SystemExit("Live tests require ARBCHK_MARKET_DATA=1 after checking venue permissions.")
    home = account_home()
    if not home.is_absolute():
        raise SystemExit("Expected an absolute account home directory.")
    binary = home / ".local/bin/arb-check"
    try:
        for path in (home, home / ".local", binary.parent, binary):
            info = path.lstat()
            expected = stat.S_ISREG if path == binary else stat.S_ISDIR
            if (not expected(info.st_mode) or info.st_uid not in (0, os.getuid())
                    or info.st_mode & (stat.S_IWGRP | stat.S_IWOTH)):
                raise SystemExit(f"Unsafe live-test installation: {path}")
    except OSError as error:
        raise SystemExit(f"Missing executable for live tests: {binary}") from error
    if not os.access(binary, os.X_OK):
        raise SystemExit(f"Missing executable for live tests: {binary}")
    # The pin and optional alias only confirm the fixed installation.
    check_pin(home / ".config/arbchk/live-test-binary", binary)
    if candidate is not None and str(candidate) != "arb-check":
        try:
            matches = os.path.realpath(candidate, strict=True) == os.path.realpath(binary, strict=True)
        except (OSError, ValueError):
            matches = False
        if not matches:
            raise SystemExit(f"Local live tests require {binary}. Omit the binary argument to use it.")
    return binary


if __name__ == "__main__":
    print(live_test_binary(*sys.argv[1:]))
