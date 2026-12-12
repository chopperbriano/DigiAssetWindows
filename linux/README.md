# Building on Linux

This fork is developed and released for Windows, but its node, CLI and unit
tests also build on Linux with gcc, from [`linux/CMakeLists.txt`](CMakeLists.txt).
That is a separate build from the Windows one: the same `src/`, `cli/` and
`tests/` sources, compiled against your distribution's libraries instead of the
Windows build's bundled ones. Every push to `master` builds it on Ubuntu 24.04
and runs the unit tests ([`linux-build.yml`](../.github/workflows/linux-build.yml)).

It gives you DigiAsset Core with this fork's fixes and additions (the
DigiStamp and custom storage pools, the web console on port 8090, the asset rule
checks and the rest in the [changelog](../CHANGELOG.md)) on a Linux box.

## Build

Ubuntu / Debian:

```sh
sudo apt install build-essential cmake pkg-config libboost-dev \
     libjsoncpp-dev libcurl4-openssl-dev libsqlite3-dev
git clone <this repository> && cd <its folder>
cmake -S linux -B build-linux -DCMAKE_BUILD_TYPE=Release
cmake --build build-linux -j"$(nproc)"
```

This produces `build-linux/digiasset_core` (the node) and
`build-linux/digiasset_core-cli`. Needs CMake 3.21+ and a C++20 compiler (gcc 11+).

Unit tests (no DigiByte Core or IPFS needed):

```sh
git submodule update --init tests/lib/googletest
cmake -S linux -B build-linux -DBUILD_TEST=ON
cmake --build build-linux -j"$(nproc)" --target Unit_Tests_run
cd build-linux && ./Unit_Tests_run
```

Only the googletest submodule is needed. The others (`vcpkg`, `jsoncpp`,
`libjson-rpc-cpp`) are the Windows build's dependencies.

## Run

The node needs what upstream DigiAsset Core needs: a synced DigiByte Core with
`txindex=1` and RPC enabled, and an IPFS (kubo) daemon. Put a `config.cfg` next to
the binary (start from [`example.cfg`](../example.cfg)) and run
`./digiasset_core` from that folder. `./digiasset_core-cli <command>` talks to the
running node, also reading `config.cfg` from the current folder.

## Differences from the Windows build

- **No pool server.** `DigiAssetPoolServer` is still Windows only; only the node
  and CLI build here.
- **Dashboard keys.** The console dashboard's single-key commands (Q, L, P and so
  on) read the Windows console, so they do nothing on Linux. Stop the node with
  Ctrl+C.
- **None of the `.ps1` scripts apply.** Installers, updaters and the pool deploy
  kit are Windows tools. Run the node under systemd or similar instead.
- **Version string.** It reports the same version as the Windows release of the
  same source, e.g. `0.3.3-win.156`, so a Linux build can be matched to a release.

## Keeping it building

New `.cpp` files under `src/` are picked up automatically. A file that only
makes sense on Windows goes in `LINUX_EXCLUDED` in `linux/CMakeLists.txt`, and
Windows-only code inside a shared file goes behind `#ifdef _WIN32`. If the Linux
job on `master` fails, the log names the file.
