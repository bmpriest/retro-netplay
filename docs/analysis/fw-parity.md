# Firmware parity

NextUI, spruce, Onion/RedOnion, muOS and Android (Strudel), as of 2026-12-15,
night: Netplay `fw/expansion` at 9b96c7d, Strudel `main` at fc830e8a. Read
from source and earlier test notes, plus device runs that day: an RG Rotate
(Android 12) and an RG35XX H (muOS 2606, Pickles) on DevBridge's network.

It gets more detailed as it goes. Stop reading when you have what you need.

## The short version

**NextUI and spruce are complete. Onion is close. muOS and Android now play
each other in both directions (`rcr.test`: 60.1 fps, no stalls, no desync),
but that is one game on one pair.**

| | State | Biggest things missing |
|---|---|---|
| **NextUI** | Shipped, the reference | N64; DS game invitations |
| **spruce** | Shipped, at parity | Only NextUI's overlay extras |
| **Onion / RedOnion** | Shipped, experimental | Game invitations; N64; proven DS |
| **muOS** | Early: one device, two games | Invitations; DS; TrimUI devices; nearly all testing |
| **Android** | In progress: two-player LAN | Invitations; internet play; about half the link systems; wider testing |

Next:

1. Cheats reach the core during a session (**A15**).
2. When a player leaves or the host ends mid-game, the other game waits 30 s
   before it says so (**H4**).
3. On a device serving someone else's access point, a **release** install still
   kills it (**H3**). Netplay-Beta no longer does.

## Highlights at a glance

**Yes**: works. **Untested**: code is there, never run on that firmware.
**Part**: works with a gap. **No**: missing. **-**: doesn't apply.

| Feature | NextUI | spruce | Onion | muOS | Android |
|---|---|---|---|---|---|
| Shared screen | Yes | Yes | Yes | Yes | Yes |
| Link cable and paired cores | Yes | Yes | Yes | Untested | Part |
| DS local wireless | Yes | Yes | Untested | No | No |
| 3-4 players | Yes | Yes | Yes | Untested | Untested |
| Ad hoc host and join | Yes | Yes | Yes | Yes | Part |
| Internet play (beta) | Yes | Yes | Yes | Untested | No |
| USB cable | Yes | Yes | - | Untested | - |
| Game invitations | Yes | Yes | No | No | No |
| Session survives the app closing | Yes | Yes | Yes | Yes | Part: kept by its notification, not across a restart (A3) |
| Feels native to the firmware | Yes | Yes | Yes | Part | Part |

## Closing the gaps, in order

| Step | Gaps | Done when |
|---|---|---|
| 1. Make the pair repeatable | T1: done | `run.sh` passes River City Ransom, Android against muOS |
| 2. Finish session correctness | A3, A15, A17, H3, H4 | Restart keeps guests; cheats are off; only Netplay's own AP is ever stopped |
| 3. Prove muOS and Android | M1-M4 | The smoke suite passes both directions, on Pickles and RetroArch |
| 4. Finish the Android feel | A6 | Translatable text |
| 5. Invitations everywhere | A8, M5, O1 | A game started on any firmware prompts on the other four |
| 6. Widen Android | A9, A11, A12 | Internet play and the missing cores |
| 7. The long tail | Everything else | As wanted |

---

## Feature detail

### Connecting

| Feature | NextUI | spruce | Onion | muOS | Android |
|---|---|---|---|---|---|
| Host on current Wi-Fi | Yes | Yes | Yes | Yes | Yes |
| Host ad hoc | Yes | Yes | Yes | Yes | Part: `DIRECT-NP-` below Android 13; `netplay-` on 13+ untested |
| Join ad hoc | Yes | Yes | Yes | Yes | Yes, may ask the player |
| Join an Android host | Yes | Untested | Untested | Yes, on a shared network | Untested |
| Find hosts (LAN and scan) | Yes | Yes | Yes | Yes | Yes |
| Wi-Fi restore after a session | Yes | Yes | Yes | Untested | Yes |
| Ad Hoc Network Switch | Yes | Yes | Yes | No: menu hidden | - |
| Disable Wi-Fi power saving | Yes | Yes | Yes | Part: no effect on H700 | - |

### Sessions

| Feature | NextUI | spruce | Onion | muOS | Android |
|---|---|---|---|---|---|
| Cores agreed per session | Yes | Yes | Yes | Yes | Yes |
| Host end reaches guests | Yes | Yes | Yes | Yes | Yes |
| Host can end and host again | Yes | Yes | Yes | Untested | Yes; not across an app restart (A3) |
| View the session's cores | Yes | Yes | Yes | Untested | Yes |
| Player list | Yes | Yes | Yes | Untested | Yes; tested with two |
| Peer lost: wait, solo or exit | Yes | Yes | Yes | Yes: the prompt | Yes: rejoin into a running game |
| Session controls in the game's menu | No | No | No | No | Yes |
| Rollback | Yes | Yes | Yes | Yes | Part: as a guest; off when it hosts (A17) |
| RetroArch host protocol | Yes | Yes | Yes | Untested | No |
| Guest's save protected | Yes | Yes | Yes | Untested | Untested |
| Saves follow the player's core | - | Yes | Yes | Untested | Untested |
| Save backups | Yes | Yes | Yes | Untested | No |
| Save states blocked | Yes | Yes | Yes | Untested | Yes |
| Fast forward held to game speed | Yes | Yes | Yes | Untested | Untested |

### App

| Feature | NextUI | spruce | Onion | muOS | Android |
|---|---|---|---|---|---|
| Front end | SDL | PyUI | Miyoo-UI | NextUI's, rebuilt | Compose |
| Onboarding and What's New | Yes | Yes | Yes | Untested | No |
| Run checks | Yes | Yes | Yes | Untested | Part: its own short list |
| Translations | - | - | - | - | No, though Strudel has Crowdin |
| Quick menu, status icon, Game Switcher | Yes | - | - | - | Menu, icon and notification |
| In a release | Yes | Yes | Yes | No | No |

### Systems

| System | NextUI | spruce | Onion | muOS | Android |
|---|---|---|---|---|---|
| NES, FDS | Yes | Yes | Yes | Yes (NES only run) | Yes |
| SNES | Yes | Yes | Yes | Untested | Yes |
| Genesis, Sega CD, 32X, Master System | Yes | Yes | Yes | Yes (Genesis only run) | Yes |
| Game Gear | Yes | Yes | Yes | Untested | Yes |
| GB/GBC, 2 players | Yes | Yes | Yes | Untested | Part: paired only |
| GB/GBC, 3-4 players | With armGBA | Yes | No | No | No |
| GBA, 2 players | Yes | Yes | Yes | Untested | Part: none with 32-bit |
| GBA, 3-4 players | Yes | Yes | Yes | Untested | No |
| Neo Geo Pocket | Yes | Yes | Yes | Untested | No |
| WonderSwan | Yes | Yes | Yes | Untested | No |
| Gamate | Yes | Yes | Yes | Untested | No |
| PlayStation | Yes | Yes | Yes | Untested | Part: one desync in six CTR runs |
| PlayStation, 32-bit with 64-bit | No | Yes, by dropping to 32-bit | Part | No | No |
| N64 | No | 64-bit only | No | Untested | No |
| DS | Yes | Yes | Untested | No | No |

Which engine each pairing picks is in [engine-matrix.md](../engine-matrix.md).
It has no muOS or Android profile yet.

---

## Gap detail

Size: **S** is hours, **M** a day or two, **L** more.

### Testing Android against muOS

Closed 2026-12-15: **T1** (`run.sh` drives muOS; `rcr.test` passes with either
device hosting. Its Android screen check used to pass on the title screen).
Also closed 2026-12-15: **T2** (both PlayStation cores rebuilt with main's patches;
no PlayStation session run since) and **T3** (Strudel's submodule follows
`fw/expansion`).

### Android

Files named `Netplay*.kt` are Strudel's.

Closed 2026-12-15:

- **A1**: a system agreed offline loads without the shim (not yet run on a device).
- **A2**: End tells the guests over the session link. A guest from before the
  link isn't told.
- **A4**: Session Cores shows the agreed engines.
- **A5**: NextUI's screens and dead rows are gone.
- **A10**: the session screen lists every player.
- Found on the devices and fixed: **joining any host failed** (no
  `session.conf`; this report had it as working), a second session counted the
  last one's guest, and Save State in a session deleted the oldest slot.
- **A7**: a session has a notification with End or Leave, from a foreground
  service; a host also holds the CPU and Wi-Fi awake (75 s with the screen off,
  on USB power; not yet on battery, or on Android 13's permission prompt).

Wrong today:

- **A3. An app restart strands guests** (M). Re-hosting an ad hoc session on
  start writes a new session ID. End then Host is fixed: End waits for the
  broker to stop.
- **A15. Cheats in a session** (S). The shim's `retro_cheat_set` passes
  through on every firmware, and Strudel's menu offers them, so one device's
  cheat can desync the game.
- **A16. The host list is patchy on an access point** (M). A muOS host showed
  in 1 of 15 samples behind a Smart Pro S's access point, and behind a Brick's
  in 6 of 6, then 11 of 30. The Brick hears every broadcast and logs
  "Multicast delivery timeout" passing them on. A low-latency Wi-Fi lock
  changed nothing (10 of 30). Needs something other than broadcast: a unicast
  probe, or join by address.
- **A17. Android hosts without rollback** (S). `NetplayController.write`
  defaults `rollback` to 0, and the host decides: River City Ransom ran at
  83 ms of delay with Android hosting and 33 ms with muOS hosting.

Not Android enough:

- **A6. English only** (M). The Netplay screens' text is hard-coded outside
  `strings.xml`, so Crowdin never sees it. (The nickname now uses Strudel's
  own keyboard.)

Missing:

- **A8. Invitations** (M). `invite_run_handler` execs `invite.sh`, which an app
  doesn't have. It needs a call into Kotlin, and an invitation fits a
  notification or dialog.
- **A9. Internet play** (M). The engine has it; the screens are placeholders.
- **A11. Cores** (L). No Android build of gpSP Plus, Gambatte link, RACE,
  WonderSwan Dual, superwhizkid or ParaLLEl N64. gpSP Plus matters most: it is
  GBA with every A30 and Mini, and GBA past two players.
- **A12. 32-bit Android** (M). The engine reports every Android device as
  64-bit, tier 3, and most pinned cores are arm64 only.
- **A13. Smaller** (S each). Save backups, RetroArch host protocol,
  onboarding, and turning off the hotspot's idle shutdown.
- **A14. DS** (L). No Android DS emulator carries Netplay's radio.

### muOS

Run so far: an RG35XX H on 2606 with Pickles, in Streets of Rage 2 with a
NextUI Brick and River City Ransom with an Android RG Rotate. RetroArch on
muOS has never run a session.

- **M1. Smoke suite** (M). Link and paired cores, both runtimes,
  saves, and Wi-Fi restore.
- **M2. TrimUI doesn't build** (M). `make app-muos` fails for tg5040, which is
  in its default platforms: `app/muos/stage-platform.sh` only knows the H700's
  key codes. `np_muos_nextui_device` also has no Brick, which would get the
  Smart Pro's 1280x720 layout.
- **M3. Updating over live hooks** (S). Archive Manager writes over the app
  while its files may be bind-mounted, the pattern that corrupted a NextUI
  card. Only the README guards it.
- **M4. Sleep** (S). Nothing writes `idle_game_inhibit`, so muOS can suspend a
  session game.
- **M5. Invitations** (M). No `invite.sh`, and nothing sends at game start.
- **M6. DS** (L). No `nds-hook.sh`; arming logs it and carries on.
- **M7. Power save** (M). H700 gets the nl80211 policy, but its driver only
  changes on a reload.
- **M8. Ad Hoc Network Switch** (S). The engine has it; `main.c` hides the row
  for every spruce-flavored build, muOS included.
- **M9. Other game's ROM for paired play** (S). `peer_rom_dirs` searches
  `<SD1>/Roms`. muOS uses `ROMS`, so that works only because the card ignores
  case, and SD2 is never searched.
- **M10. Subnet clash** (S). Hosting while on another Netplay network puts two
  interfaces on 10.0.0.0/24.
- **M11. More devices** (M). Smart Pro and RK boards aren't mapped.
- **M12. Release** (S). `make release` and `check-release.py` skip muOS.

### Onion / RedOnion

- **O1. Invitations** (M). No `invite.sh`, and the hooks send none.
- **O2. DS** (M). DraStic is hooked but untested; no DSperate.
- **O3. PlayStation with spruce 32-bit** (S). The two zips ship different PCSX
  builds ([known-issues.md](../known-issues.md)).
- **O4. GB/GBC past two players** (M). No armGBA.
- N64 and mGBA Dual are beyond the hardware; USB cable is not offered.

### spruce

- **P1. arqGBA doesn't pair with NextUI's armGBA** (M). Such pairs play mGBA
  Dual or gpSP Plus. Shipping arqGBA on NextUI would close it.
- **P2. Device coverage** (M). Most models besides the Brick, A30, Mini Flip
  and RG35XX H are untested.

### NextUI

- **N1. DS invitations** (M). DSP.pak and NDS.pak bypass MinArch, which sends
  them.
- **N2. Invitations need Varnish** (M) to be received.
- **N3. N64** (M). No NextUI core in the engine's reach.
- **N4. PlayStation across word sizes** (L). No 32-bit frontend to drop to, so
  it plays offline.

### Every handheld

- **H3. A release install stops any access point** (S). It finds `hostapd` and
  `udhcpd` by name, so Host over Wi-Fi, End, Off and Restore Wi-Fi kill another
  app's, such as DevBridge's, and strand every device on it. Fixed for
  Netplay-Beta (e284baf): it touches only daemons on Netplay's own config, and
  refuses ad hoc, driver reload and restore while another app serves a
  network. Verified on a spruce Brick serving DevBridge's network. For
  release, drop the `is_beta_pak()` conditions. One path remains in Beta: a
  NextUI guest of an ad hoc session restarts `wpa_supplicant` by name when it
  leaves, which would stop another app's supplicant-served AP started since.
- **H4. A session's end is slow to show in a game** (M). The shim never learns
  that a player left or the session ended: the other game says "Waiting for
  other player" for 30 s, then offers Wait, Solo or Exit. The session link
  knows within 3 s. Strudel covers only a guest hearing the host's end.
- **H5. The wrong address shown on a device serving a network** (S). A Brick
  serving DevBridge's 10.44.0.1 said "Hosting on 192.168.0.143", its house
  address; joining 10.44.0.1 works.

### Every handheld, with an Android host

- **H1. Address display** (S). `adhoc_address` in `app/main.c` recognizes only
  10.0.0.x, so the status column is blank on an Android host's network.
- **H2. Lag** (M). 17% of frames stalled with the Rotate hosting a Smart Pro S
  on 2026-12-13. The Smart Pro S's power save was on; not yet re-measured.

---

## What Android won't allow

These are not gaps to close. Details and how each was checked are in
[android-parity.md](android-parity.md).

- CPU pinning.
- Disconnecting the home Wi-Fi, so no Ad Hoc Network Switch.
- Power-save control on a network Android hosts.
- USB networking without root.
- Joining a new network without the chance of a system prompt.
- Choosing a plain `netplay-` name below Android 13.

## Sources

- [features.md](../features.md): what shipped and how far it is proven.
- [known-issues.md](../known-issues.md): bugs in shipped behavior.
- [spruce-parity.md](spruce-parity.md) and [android-parity.md](android-parity.md):
  to be folded into this document. Where they disagree, this one is newer
  (spruce-parity still calls the Ad Hoc Network Switch NextUI-only).
- [muos-port-plan.md](../muos-port-plan.md) and
  [android-progress.md](../android-progress.md): the device runs cited here.
