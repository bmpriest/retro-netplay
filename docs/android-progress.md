# Android (Strudel) progress

Working notes for the Android integration. Rig: RG Rotate (Android 12, `ROTATE11541306`)
and a Brick (`tg5040`, v1.3.1). Strudel lives at `~/dev/personal/sbc/fws/strudel`.

## Status, 2026-12-09

- Netplay screens in Strudel's Settings: Host, Join, End Session.
- Join lists hosts announcing on the current network and `netplay-*` networks in
  range. Picking a host on an ad hoc network moves the device there and arms
  `peer=10.0.0.1`. Scanning needs location permission and Location on.

## Runs

| Test | Network | Join | Result | Notes |
|---|---|---|---|---|
| `rcr.test` | house Wi-Fi | GUI | FAIL | 47.5 fps; link p95 up to 195 ms; no desyncs |
| `rcr.test` | Brick ad hoc | armed by hand | PASS | 57.9 fps, delay 3; no desyncs |

Brick hosting, Rotate as guest, harness over USB.

## Known

- `rcr.test`: the Start retry can open the game's pause menu, and the random
  input then ends up on the password screen. The test checks only the HUD.
  Deferred on request.
- The small APK (`scripts/dev-small.init.gradle`) leaves out `fbneo`,
  `mame2003_plus`, `swanstation`, `pcsx_rearmed`, `genesis_plus_gx`,
  `mednafen_pce_fast` and `mednafen_vb`.
- Android below 10 can't join an ad hoc network (no `WifiNetworkSpecifier`).

## Join, 2026-12-09 (device-tested: Rotate guest, Brick host)

- Starting on house Wi-Fi, Join listed the Brick and moved the Rotate to its ad hoc
  network. No approval tap was asked for on this run.
- A game opened from Strudel's library in that session: PASS, 56 fps both sides.
  The shim's sockets follow `bindProcessToNetwork`.
- Not yet run: scan-only discovery (host unreachable over the LAN).
- `am force-stop` releases the network request, so `OPEN_GAME` on the guest leaves
  the ad hoc network. Harness runs need `cmd wifi connect-network` or a library launch.

## Core recipes and suite, 2026-12-09 (device-tested over Brick ad hoc, Rotate guest)

| Test | Android core (`cores/build-android.sh`) | Result |
|---|---|---|
| `sf2` | `mednafen_supafaust` | PASS, 60.1 fps |
| `sor2` | `picodrive` | PASS, 59.9 fps |
| `mariodx` | `gambatte_dual` | PASS, 59.7 fps |
| `gg-outrun` | `gearsystem_link` | PASS, 59.9 fps, new `refs/android` |
| `mkart` | `mgba_dual` | PASS, 59.5 fps, new `refs/android` |
| `ctr` | `pcsx_rearmed_netplay` | PASS, 59.1 fps, no desyncs |
| `gamate-wcs` | none yet | the Brick has no Gamate ROMs |

- Cores are pushed to `files/cores` by hand so far. They still need bundling in
  Strudel's `jniLibs` and choosing in `NetplayHook.sessionCore`.
- New recipes are arm64 only.
- `mkart`: the host's extra A confirmed the cup and collapsed the list the check
  wants. It now presses only until the track screen shows. Not yet rerun on two
  handhelds.
- `ctr`: PCSX writes its compiler string into every state, and sessions hash whole
  states. Dumps showed that 60-byte label was the only difference, so the Android
  build writes the handhelds' label (`cores/patches/android/pcsx-rearmed-001-build-info.patch`).
  If the handhelds' 64-bit compiler changes, this must change with it.

## To do

- Bundle the pinned cores in Strudel and choose them in `NetplayHook.sessionCore`.
- Scan-only Join: a host that can't be heard over the LAN.
- Android hosting a game; `mariodx` hosted by Android stopped at its menu before.
- `gamate-wcs` (needs ROMs and a `superwhizkid` recipe), `rcr.test`'s Start retry.
- 32-bit builds of the new recipes.
