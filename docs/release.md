# Releases

## Artifacts

| Archive | Extraction location | Installed application |
| --- | --- | --- |
| NextUI-Netplay-Complete.zip | SD `Tools/<PLATFORM>/Netplay.pak/` (pak at the zip root, as the Pak Store installs it) | Netplay.pak/ |
| Spruce-Netplay-Complete.zip | SD root | App/Netplay/ |
| Onion-Netplay.zip | SD root | App/Netplay/ |

NextUI includes all five platform builds, Varnish on its supported platforms,
ordinary Gambatte/gpSP, both paired cores where built, MGBA.pak, DSP.pak, the
DraStic radio overlay (NDS.pak itself comes from the Pak Store), and
ARMv7/AArch64 compatibility cores. The pak's contents sit at the zip root, as
the Pak Store installs them.
Spruce includes AArch64 builds (`tg5040`, `tg5050`, `my355`, `h700`) and
ARMv7 builds (`my282` for the A30, `my285` for the Mini family), the shims,
ordinary/paired cores, the DraStic radio, Netplay's AArch64 DSperate, the PyUI
frontend/license and AArch64 compatibility cores. Its `netplay.elf` is the
headless engine behind PyUI (`app/spruce/engine.c`) and links only libc, so no
NextUI runtime, SDL or stub libraries are packaged. It uses
Spruce's installed RetroArch and DS emulators rather than installing NextUI
paks. Its target device matrix is in [spruce-parity.md](analysis/spruce-parity.md).
No ROMs are packaged, and nothing is downloaded in-app: each firmware gets one
pak with its compatibility cores bundled (decided 2026-12-04; there is no
separate Core edition).

The old `Netplay.pak.zip` remains an intermediate base package, and
`compatibility-cores.zip` remains a standalone compatibility pack, for builds
and tests.

## Build

Use the pinned sibling build-platforms checkout (or set `BUILDER`) and Docker.
The Makefile fetches/builds pinned source dependencies where required.

`make release` builds a release from a clean commit: it rebuilds the apps and
shims, then packages and checks all three zips and prints their SHA-256 sums.
It reuses the built cores, so build them first (below) on a fresh checkout or
after a core pin or patch changes; `check-netplay-cores` refuses stale ones.

```sh
make app app-spruce shim
make cores
make cores-gambatte-dual
make cores-mgba cores-mgba-dual
make cores-gpsp-plus cores-tgbdual
make compatibility
make cores-dsp cores-nds varnish udhcpd
make test
make dist-complete
```

Build prerequisites are explicit for Complete compatibility cores. Artifacts
are under `dist/`. `SPRUCE_PLATFORMS` defaults to
`tg5040 tg5050 my355 h700 my282 my285`; do not advertise models whose
build/runtime is omitted. Build scripts support mGBA on all five NextUI platform directories;
performance limits, particularly the A30, remain.

Before shipping, verify ZIP integrity, both layouts, executable modes, AArch64
machine types for the Spruce runtime, packaged dependencies, and absence of
ROMs, mutable sessions, credentials and test artifacts. Record SHA-256 sums. The validator
checks every packaged Netplay binary's build stamp (`netplay-build:<commit>`)
against the current checkout, with a clean tree.
Use a clean checkout or record the final commit; packaging does not publish a
GitHub release. The final source commit includes the reviewed UI and harness
changes. Historical test reports must retain their original results and
measurement limitations.

### Onion and RedOnion

Build from a clean checkout with Miyoo-UI available (set `MUI_DIR` if needed).
Onion uses the `my285` app and the `my282` ARMv7 shim and cores.

```sh
make app-onion shim PLATFORMS=my282
make compatibility-sources
make cores-gambatte PLATFORMS="my282 tg5040"
make cores-gpsp cores-gambatte-dual cores-mgba cores-mgba-dual PLATFORMS=my282
make cores-gearsystem cores-tgbdual cores-gpsp-plus compatibility-armv7 compatibility-link
make dist-onion
```

`dist-onion` requires the ordinary and paired Gambatte and mGBA builds, gpSP,
gpSP Plus, Gearsystem Link, TGB Dual and all nine shared-revision ARMv7
compatibility cores (RACE and WonderSwan Dual come from `compatibility-link`).
The archive places the cores under `App/Netplay/cores/`; with `BETA=1`, under
`App/Netplay-Beta/` in `dist/Onion-Netplay-Beta.zip`.

## Runtime requirements and scope

Spruce reads `App/Netplay/config.json` to filter the app by model/family. The
launcher maps the actual firmware name to a packaged build and selects the
matching PyUI device/display setup. This allowlist is deliberate: other
64-bit nightly targets are not automatically covered. The native binary's
presence alone cannot establish architecture compatibility. The my355
engine (Flip and dArkMoss) is built with the H700 toolchain; its cores remain
the my355 builds.

Hardware exercise has focused on the Spruce Brick, RG35XX H, A30 and Mini
Flip; the remaining models are covered by their builds but untested. Spruce's
32-bit RetroArch is routed; DS local wireless is tested on 64-bit devices only.
Netplay chooses each session's core ([engine-matrix.md](engine-matrix.md));
hybrid traffic defaults on and verbose logs default off.

## Publishing

`pak.json` on the default branch is what the Pak Store reads, hourly: it
downloads `{repo_url}/releases/download/{version}/{release_filename}`. So:

1. Build with `make dist-complete` from the commit you will tag.
2. Tag that commit with `pak.json`'s `version` exactly (e.g. `v1.1.0`), publish the
   GitHub release and upload both Complete zips.
3. Only then push a `pak.json` version bump to the default branch.

Use plain `vX.Y.Z` versions. The store compares versions number by number and
reads a suffix such as `b` or `-rc1` as 0, so a beta would never be followed
by its final release. Ship betas as GitHub pre-releases without changing
`pak.json`.
