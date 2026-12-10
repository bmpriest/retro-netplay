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

- Cores are bundled in Strudel's APK (`task cores:netplay`) and chosen by system in
  `NetplayHook.sessionCore`.
- New recipes are arm64 only.
- `mkart`: the host's extra A confirmed the cup and collapsed the list the check
  wants. It now presses only until the track screen shows. Not yet rerun on two
  handhelds.
- `ctr`: PCSX writes its compiler string into every state, and sessions hash whole
  states. Dumps showed that 60-byte label was the only difference, so the Android
  build writes the handhelds' label (`cores/patches/android/pcsx-rearmed-001-build-info.patch`).
  If the handhelds' 64-bit compiler changes, this must change with it.

## Android hosting, 2026-12-10 (device-tested over Brick ad hoc, Rotate host)

`testing/devbridge/arm-android-host.sh` arms it; the Brick keeps the network up.
Cores come from the APK, chosen by `NetplayHook.sessionCore`, not named by the test.

| Test | Result | Avg fps |
|---|---|---|
| `sf2` | PASS | 57.5 |
| `sor2` | PASS | 58.0 |
| `mariodx` | PASS | 59.5 |
| `gg-outrun` | PASS, new `refs/android` | 59.2 |
| `mkart` | PASS | 59.2 |
| `ctr` | 5 of 6 full runs PASS, new `refs/android` | 59.3-59.8 |

- `ctr`, accepted for now at 5 of 6: one run logged `DESYNC at frame 6900` mid-race, recovered by a resync, and
  failed `check.sh`. It was the only full run without state dumps on, so the dumps'
  extra work may be hiding it. No states were captured. Brick-hosted CTR is one
  clean run, so that direction isn't shown to be free of it.
- Not tested: a game hosted from the GUI's Host. A handheld doesn't list Android
  hosts yet (`ANDROID_MAGIC`), so the harness arms both sides.

## NextUI's menus in Strudel, 2026-12-10

`NetplayMenus.kt` builds each screen's rows as `app/main.c` does, and hints come from
`launcher/common/pak_hints.json`, copied at build time. Dimmed rows can't work on
Android yet and say so when pressed.

- Working: Host over WiFi, Find hosts (both kinds), the armed session screen, Nickname,
  Cores (real per device), Session Cores, Hybrid, Rollback, compatibility cores, Force
  compatibility, Verbose logs, Run checks, Restore Wi-Fi, Turn Off.
- Look only: ad hoc hosting, USB cable, Internet, Host protocol, Power Saving, Ad Hoc
  Switch, Session save backups, Overlay, Quick Menu Buttons, and the pak and Varnish
  prompts (under Debug > Other NextUI screens).
- Not ported: first-run onboarding, the managed-pak progress screen, the restore-backup
  checklist. Long titles are cut off beside the status bar.
- Not device-tested: saving a nickname, and a toggle's effect on the session file.

## Hosting on Wi-Fi Direct, 2026-12-10 (device-tested: Rotate host, Brick guest)

An ordinary app can raise a Wi-Fi Direct group: no root, no prompt on the Rotate, and it
stays on its own Wi-Fi. Android requires a name starting `DIRECT-xy`; the group owner is
`192.168.49.1`. Host > Create ad hoc network does this. A stock `wpa_supplicant` joined.
River City Ransom, from Strudel's library, 90 seconds of input, no desyncs in any run:

| Group channel | Result | Avg fps | Input delay |
|---|---|---|---|
| 2412, Wi-Fi on 2457 | PASS | 57.2 | 6, one 208-frame stall |
| 2457, same as Wi-Fi | PASS | 59.6 | 3 |
| 2457, same as Wi-Fi | PASS | 59.4 | 3 |
| 2457, same as Wi-Fi | FAIL, never connected | - | - |

- The failure: the Brick reached the Rotate by ping and the Rotate listened on 55437 on a
  later run, but the Brick's shim logged no connection. Cause unknown.
- Pinning only works when the device's Wi-Fi is on 2.4 GHz; on 5 GHz it falls back to the
  band, as in the first row. The Rotate's house Wi-Fi moved between bands today.
- One game and one pair of devices. Not tried: phones, the Thor, Android 13+ permissions.
- The Brick joined with a throwaway script. Handhelds need:
  - `NS_validAdhocSsid` and `adhoc-join.sh` to accept the `DIRECT-` name;
  - not to assume the host is at `10.0.0.1`;
  - a way to hear of the group, since announcements don't cross networks.
- Strudel bugs: restarting the app recreates the group and strands its guests, the group
  outlives the app's process, and the main screen doesn't show the group's address.

## To do

- Later: `ctr`'s intermittent desync with Android hosting, without dumps changing the timing.
- Scan-only Join: a host that can't be heard over the LAN.
- `gamate-wcs` (needs ROMs and a `superwhizkid` recipe), `rcr.test`'s Start retry.
- 32-bit builds of the new recipes.
