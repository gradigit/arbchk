# Contributing

Start from the build and test instructions in the README. Keep changes focused and include a deterministic regression test. Document units, time sources, fee assumptions, network identity and precision where relevant. Preserve unknown states, stale-book exclusions and bounded output.

Use generated records, invented prices and local loopback fixtures. Contribute only material you are authorized to distribute under the project license. Do not submit captures, personal configuration, screenshots of real markets, account data, tokens, private URLs, vendor rankings or verbatim documentation examples. Cite public specifications when explaining protocol behavior.

Run the native suite and any affected Python tests. For security issues follow SECURITY.md. Maintainers review contributions and checks before merging. A contribution grants no authority to run exchange tests, publish a release or replace a local executable.

Run offline CLI and terminal validators through CTest in a trusted build directory. CTest selects the directory containing the target, and the validators invoke fixed filenames there. For terminal measurements, run `python3 ../native/validation/tui_pty.py --measure` from a single-configuration `build` directory.

Live validation is optional and requires the market-data opt-in. The POSIX validation scripts use the current account’s installed `~/.local/bin/arb-check`. Use a regular executable and keep the installation path free of symlinks and group or other write permissions. If present, `~/.config/arbchk/live-test-binary` must contain that absolute path. A supplied executable argument can confirm the installation but cannot select a different program. End users may still run the CLI from other locations.

## Pinned dependencies

The compiler, CMake, Ninja, mold and the static libcurl are pinned in `toolchain/Dockerfile`; bump one by changing its version and SHA-256 together. The image tag is a hash of that file, so `toolchain/run` rebuilds the image on the next use. CMake fetches the libraries that are built from source (nlohmann/json, Boost.Multiprecision, simdjson, Glaze) at configure time, and IXWebSocket for the tests only, which use it as a loopback WebSocket server. Each is pinned by URL and SHA256 in `CMakeLists.txt` or `native/cmake/ixwebsocket.cmake`. Dependabot does not update these pins. When bumping one, update its `URL_HASH`, rebuild, and run the full suite before merging.

## Releases

The project version lives in `CMakeLists.txt`, `pyproject.toml` and the skill metadata. Keep the skill changelogs aligned with it, and tag the release commit (for example `v1.10.2`) so the published artifacts have a verifiable source.
