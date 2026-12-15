# Android (Strudel) and handheld parity

Current code, 2026-12-13: Netplay.pak `ofw/android` at 1891ed0 with uncommitted
changes, and Strudel `main` at a0293be5 with uncommitted changes. Compared
against Netplay on NextUI and spruce, leaving out NextUI's overlay features
(the Varnish quick menu, status icon, GameSwitcher entry and the Overlay
settings page). Rig: RG Rotate (Android 12) and TrimUI Smart Pro S (tg5050,
NextUI). Working notes are in [android-progress.md](../android-progress.md).

"New" marks what exists in code but has not run on a device yet.

## How Android runs Netplay

The shim is the same code on every platform (`shim/android`). Since this
change the engine's session services are too: `app/android` builds the broker
and its sources as a static library with `NETPLAY_ANDROID`, and Strudel runs
them on threads of its own process (`NetplayEngine.kt`):

- **Host:** `np_broker_main` (the broker's `main`), until the session file
  goes. It serves the core check on 55439, announces the session as a
  handheld host does, and keeps the session link.
- **Guest:** `NS_compatSync` before arming, then `np_broker_main --guest`, the
  guest agent, until the session ends here or the host ends it.

Android can't exec from app storage, so the broker isn't a separate process.
It installs no signal handlers on Android, and its only exit is the one it
already had: the session file going.

`NETPLAY_ANDROID` finds cores through a pak layout Strudel makes of links to
the cores it builds at the handhelds' pins (`cores/build-android.sh`):

| Pak path | Cores |
| --- | --- |
| `cores/android/` (installed) | fceumm, picodrive, mednafen_supafaust, pcsx_rearmed |
| `cores/compatibility/aarch64/` | fceumm, picodrive, mednafen_supafaust, snes9x (Supafaust), pcsx_rearmed |
| `cores/override/android/` | gambatte_dual, mgba_dual, gearsystem_link |

Strudel's other cores are not Netplay's builds and stay out of the layout.
Paired engines load the paired core itself on Android (`engine_core.GB` names
`gambatte_dual`), since there is no single-console build beside it. Strudel
loads `engine_core.<SYS>` as the handhelds' launchers do, and falls back to
its old per-system table only when a session carries no engine choice.

## Sessions and networks

| Feature | NextUI / spruce | Strudel |
| --- | --- | --- |
| Host on the current Wi-Fi | Yes | Yes |
| Host on an ad hoc network | `netplay-XXXX` (hostapd) | New: `netplay-XXXX` (local-only hotspot, Android 13+), `DIRECT-NP-XXXX` (Wi-Fi Direct, Android 12 and where the hotspot is refused) |
| Ad Hoc Network Switch | Yes | No: apps can't disconnect the station (see below). Not in Strudel's menus |
| Join an ad hoc network without a prompt | Yes | No: Android asks the player for each new network |
| Host / join over USB cable | Brick, H700 | No: needs root (see below). Not in Strudel's menus |
| Host / join over Internet (beta) | Yes | No UI. The code is compiled into the engine. |
| Join: hosts announced on the LAN | Yes | Yes |
| Join: ad hoc networks by scan | Yes | Yes, `netplay-` and `DIRECT-NP-` |
| Handhelds list and join an Android host | n/a | New: the broker's announcements, and the `DIRECT-NP-` scan |
| Core check (compatibility cores, engines, paired cores, link options, rollback) | Yes | New: the same C code, as host and as guest |
| Session link, resync when the host changes the session | Yes | New |
| Host ends the session: guests clean up | Yes | New: the guest agent removes the session file and Strudel drops the network |
| 3-4 players | Yes | Partly: the broker admits up to three guests and the shim is the same, but the session screen shows P1/P2 only and never lists who joined |
| Session survives the app closing | Yes | Yes: Strudel is the home app, and the broker is a thread of its process |
| Game invitations | Send on game start; accept prompt | No: none sent, and no `invite.sh` to receive one |
| Host protocol: RetroArch | Yes | No |
| Hybrid network traffic | Yes | Yes |
| Rollback | Yes | Yes (shim) |
| Input delay follows the Wi-Fi | Yes | Yes (shim) |
| Peer lost: Wait / Continue solo / Exit | Yes | Yes (shim draws it) |
| Save states and rewind blocked in a session | Yes | Yes: the shim refuses serialize/unserialize |
| Speed changes blocked in a session | Yes | Not checked |
| Host's save authoritative | Yes | Yes (shim) |
| Session save backups | Yes | No |
| Disable Wi-Fi power saving | Setting | No setting, and not in Strudel's menus: Strudel holds a low-latency Wi-Fi lock during games, which covers the station only, not a network Strudel hosts |
| CPU pinned to performance during a session | Yes | No: cpufreq is closed to apps. The shim's attempt fails and is logged; Android devices are expected to have the headroom |
| Wi-Fi restore / watchdog | Both | Restore Wi-Fi; no watchdog (Android rejoins its own network when the request is released) |
| Nickname, verbose logs, checks, force compatibility | Yes | Yes |
| Cores page | Yes | Yes, per device |
| Session Cores page | The agreed cores | Worked out in Kotlin, not read from the agreed session |
| Onboarding | Yes | Not ported |
| Turn Off Netplay | Yes | Yes |

## What Android doesn't allow

Checked on the RG Rotate (Android 12) from Strudel's sandbox (`run-as` on the
debug build), unless marked otherwise. Targeting SDK 36.

- **CPU pinning.** The shim sets each cpufreq policy to `performance` and
  raises `scaling_min_freq` during a session. On Android those files belong
  to `system` and an app gets `Permission denied`, so sessions run on the
  device's own scaling. What Android offers instead are only hints:
  sustained performance mode, `PerformanceHintManager` (12+) and Game Mode.
  Handheld builds often ignore them.
- **Netlink and the ARP table.** `ip -4 addr show` fails (`Cannot bind
  netlink socket: Permission denied`, Android 11+), and `/proc/net/arp` is
  unreadable. So `NS_localIP` and `NS_hotspotClients` return nothing on
  Android.
  - The broker's guest list falls back to the core check's peers, so
    `broker.status` still lists guests.
  - `invite_from_peer`'s same-subnet fallback has nothing to compare against.
    Invitations need another source for the local address (Java's
    `NetworkInterface`, or `getifaddrs`).
  - Apps aren't told who joined a local-only hotspot or Wi-Fi Direct group
    (the hotspot's client list needs `NETWORK_SETTINGS`), so Strudel only
    learns of a guest when its core check arrives.
- **Joining needs a tap.** A `WifiNetworkSpecifier` request shows a system
  dialog. Android remembers approval only for the same network, and each
  session's `netplay-XXXX` is new, so expect the dialog on every join. Going
  by Android's documentation; not yet seen on the Rotate.
- **The home Wi-Fi stays connected.** Apps can't disable Wi-Fi or disconnect
  it (targetSdk 29+), so an Android host runs its ad hoc network beside the
  station connection. On the handhelds the Ad Hoc Network Switch drops the
  station.
  - When the two use different channels, the radio time-shares between them,
    which costs latency. In the 2026-12-13 test both were on 2457 MHz.
  - The player can avoid it by disconnecting from the home network in
    Settings before hosting.
- **No power save control for the network Android hosts.** Strudel's
  low-latency Wi-Fi lock covers the station connection only. Nothing lets an
  app turn off power save on a Wi-Fi Direct group owner or local-only hotspot.
  Suspected, not measured, as the Android side of the lag in the 2026-12-13
  River City Ransom session.
- **No USB networking.** Netplay's cable mode builds a USB gadget through
  configfs, which needs root. Android's USB tethering can only be switched on
  by the player in Settings, and whether a handheld can join that way is
  untested.

Strudel's menus leave out what these rule out: USB cable play, the Ad Hoc
Network Switch and Disable Wi-Fi Power Saving.

Not Android limits, though they can look like it:

- **Invitations:** `invite_run_handler` forks `/bin/sh launcher/invite.sh`,
  which shouldn't run in an app process and doesn't exist in Strudel's pak
  layout. Today invitations are dropped with "no invite.sh on this firmware".
  The handler can call into Kotlin instead. Strudel is the home app and runs
  games in its own process, so it can show the prompt.
- **The hotspot's auto-shutdown:** Android 13+ stops a local-only hotspot that
  has had no clients for a while. `SoftApConfiguration.Builder
  .setAutoShutdownEnabled(false)` is available through the same reflection
  that names the network. Not set yet.
- **RetroArch host protocol, N64, NDS:** these depend on Strudel's runner and
  on which cores have Android builds, not on Android.

## Systems

| System | NextUI / spruce | Strudel |
| --- | --- | --- |
| FC/NES, FDS | FCEUmm | FCEUmm |
| SFC/SNES | Supafaust, then Snes9x | Supafaust |
| MD, Sega CD, 32X, Master System | PicoDrive | PicoDrive |
| Game Gear | Gear-to-Gear, Gearsystem, PicoDrive | Gear-to-Gear, PicoDrive |
| GB/GBC | Gambatte Dual, Gambatte link, TGB Dual, armGBA (3-4) | Gambatte Dual: two players, and nothing in common with a peer without it |
| GBA | armGBA, mGBA Dual, gpSP Plus, gpSP | mGBA Dual: two players, and nothing in common with 32-bit devices |
| Neo Geo Pocket / Color | RACE Dual | No Android build |
| WonderSwan / Color | WonderSwan Dual | No Android build |
| Gamate | superwhizkid Dual, superwhizkid | No Android build |
| PlayStation | PCSX ReARMed | PCSX ReARMed (64-bit) |
| N64 | ParaLLEl (64-bit spruce) | No |
| NDS local wireless | DSperate, DraStic | No |

A system with no engine both devices have gets `engine_none.<SYS>=1`; the
handhelds' launchers play it offline. Strudel doesn't read `engine_none` yet
and falls back to its per-system table.

## Remaining, in order

1. Device-test the engine: a handheld joins an Android host, and Android joins
   a handheld host.
2. The session screen: list guests from `broker.status`, and read Session Cores
   from the session file.
3. Android builds of Gambatte, gpSP Plus, TGB Dual, RACE Dual, WonderSwan Dual
   and superwhizkid (`cores/build-android.sh`): most of the system gaps, and
   3-4 player GB and GBA.
4. Invitations: send one when a game starts, and offer one in Strudel's UI.
   Needs a Kotlin handler in place of `invite.sh`, and a local address that
   doesn't come from `ip`.
5. Internet play: the engine has it; Strudel needs the screens.
6. Read `engine_none.<SYS>` and play offline, as the launchers do.
7. The 32-bit (armeabi-v7a) engine would claim the 64-bit compatibility
   cores. Strudel's pinned cores are 64-bit only so far.
8. Turn off the local-only hotspot's auto-shutdown.
9. Measure the lag on the Android host's side: with the Smart Pro S's power
   save off, and with the Rotate disconnected from the home network.
