# Firmware parity

NextUI, spruce, Onion/RedOnion, muOS and Android (Strudel), as of 2026-12-15:
Netplay `fw/expansion` at d1681f0, Strudel `main` at a0293be5 plus its
uncommitted work. Read from source and from earlier test notes. No device was
run for this report.

It gets more detailed as it goes. Stop reading when you have what you need.

## The short version

**NextUI and spruce are complete. Onion is close. muOS plays but is barely
tested. Android plays, but can't yet be trusted to agree on or end a session,
and still looks like NextUI.**

| | State | Biggest things missing |
|---|---|---|
| **NextUI** | Shipped, the reference | N64; DS game invitations |
| **spruce** | Shipped, at parity | Only NextUI's overlay extras |
| **Onion / RedOnion** | Shipped, experimental | Game invitations; N64; proven DS |
| **muOS** | Early: one device, one game | Invitations; DS; TrimUI devices; nearly all testing |
| **Android** | In progress: two-player LAN | Reliable session end and core choice; invitations; internet play; 3-4 players; about half the link systems; an Android feel |

Before Android can be tested against muOS:

1. The test harness can't drive muOS (**T1**).
2. Android runs a game Netplay agreed to play offline, and desyncs (**A1**).
3. Android never tells guests it ended the session (**A2**).
4. Both devices' PlayStation cores need rebuilding (**T2**).

## Highlights at a glance

**Yes**: works. **Untested**: code is there, never run on that firmware.
**Part**: works with a gap. **No**: missing. **-**: doesn't apply.

| Feature | NextUI | spruce | Onion | muOS | Android |
|---|---|---|---|---|---|
| Shared screen | Yes | Yes | Yes | Yes | Yes |
| Link cable and paired cores | Yes | Yes | Yes | Untested | Part |
| DS local wireless | Yes | Yes | Untested | No | No |
| 3-4 players | Yes | Yes | Yes | Untested | Part |
| Ad hoc host and join | Yes | Yes | Yes | Yes | Part |
| Internet play (beta) | Yes | Yes | Yes | Untested | No |
| USB cable | Yes | Yes | - | Untested | - |
| Game invitations | Yes | Yes | No | No | No |
| Session survives the app closing | Yes | Yes | Yes | Yes | Part |
| Feels native to the firmware | Yes | Yes | Yes | Part | No |

## Closing the gaps, in order

| Step | Gaps | Done when |
|---|---|---|
| 1. Make the pair testable | T1, T2 | `run.sh` passes River City Ransom, Android against muOS |
| 2. Make Android sessions correct | A1-A4 | End, re-host and no-common-core behave as on a handheld, both directions |
| 3. Make Android feel like Android | A5-A7 | No NextUI-only screens; system keyboard; session notification |
| 4. Prove muOS | M1-M4 | The smoke suite passes on Pickles and on RetroArch |
| 5. Invitations everywhere | A8, M5, O1 | A game started on any firmware prompts on the other four |
| 6. Widen Android | A9-A12 | Internet, 3-4 players and the missing cores |
| 7. The long tail | Everything else | As wanted |

---

## Feature detail

### Connecting

| Feature | NextUI | spruce | Onion | muOS | Android |
|---|---|---|---|---|---|
| Host on current Wi-Fi | Yes | Yes | Yes | Untested | Yes |
| Host ad hoc | Yes | Yes | Yes | Yes | Part: `DIRECT-NP-` below Android 13; `netplay-` on 13+ untested |
| Join ad hoc | Yes | Yes | Yes | Yes | Yes, may ask the player |
| Join an Android host | Yes | Untested | Untested | Untested | Untested |
| Find hosts (LAN and scan) | Yes | Yes | Yes | Yes | Yes |
| Wi-Fi restore after a session | Yes | Yes | Yes | Untested | Yes |
| Ad Hoc Network Switch | Yes | Yes | Yes | No: menu hidden | - |
| Disable Wi-Fi power saving | Yes | Yes | Yes | Part: no effect on H700 | - |

### Sessions

| Feature | NextUI | spruce | Onion | muOS | Android |
|---|---|---|---|---|---|
| Cores agreed per session | Yes | Yes | Yes | Yes | Part: A1 |
| Host end reaches guests | Yes | Yes | Yes | Untested | No: A2 |
| Host can end and host again | Yes | Yes | Yes | Untested | Part: A3 |
| View the session's cores | Yes | Yes | Yes | Untested | No: guessed, A4 |
| Player list | Yes | Yes | Yes | Untested | Part: P1/P2 only |
| Peer lost: wait, solo or exit | Yes | Yes | Yes | Untested | Untested |
| Rollback | Yes | Yes | Yes | Untested | Untested |
| RetroArch host protocol | Yes | Yes | Yes | Untested | No |
| Guest's save protected | Yes | Yes | Yes | Untested | Untested |
| Saves follow the player's core | - | Yes | Yes | Untested | Untested |
| Save backups | Yes | Yes | Yes | Untested | No |
| Save states blocked | Yes | Yes | Yes | Untested | Untested |
| Fast forward held to game speed | Yes | Yes | Yes | Untested | Untested |

### App

| Feature | NextUI | spruce | Onion | muOS | Android |
|---|---|---|---|---|---|
| Front end | SDL | PyUI | Miyoo-UI | NextUI's, rebuilt | Compose, copying NextUI's |
| Onboarding and What's New | Yes | Yes | Yes | Untested | No |
| Run checks | Yes | Yes | Yes | Untested | Part: its own short list |
| Translations | - | - | - | - | No, though Strudel has Crowdin |
| Quick menu, status icon, Game Switcher | Yes | - | - | - | - |
| In a release | Yes | Yes | Yes | No | No |

### Systems

| System | NextUI | spruce | Onion | muOS | Android |
|---|---|---|---|---|---|
| NES, FDS | Yes | Yes | Yes | Untested | Yes |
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

- **T1. The harness doesn't know muOS** (M). `testing/devbridge/run.sh`
  `platform_of` looks only under `/mnt/SDCARD` and stops with "no Netplay".
  `check.sh`, `sync.sh` and `quit.sh` don't know muOS's paths or Pickles.
  `ctl.sh` and DevBridge already do.
- **T2. Stale PlayStation cores** (S). The aarch64 compatibility PCSX and the
  Android PCSX in `dist/` both predate main's rollback patches, though both
  apps now announce them (`NPF_PCSX_EXACT_CLOCK`). Rebuild both before any
  PlayStation run.
- **T3. Strudel's submodule** (S). It is at 1891ed0 with a dirty copy of what is
  now committed, tracks `ofw/android`, and its remote is the old
  `~/dev/personal/sbc/` path, which no longer exists.

### Android

Files named `Netplay*.kt` are Strudel's.

Wrong today:

- **A1. `engine_none` is ignored** (S). `NetplayHook.sessionCore` falls back to
  its per-system table, so a system the session agreed to play offline runs
  under Netplay on cores that don't match.
- **A2. Ending doesn't notify** (S). `NetplayController.end` only deletes the
  session file. The engine's `notify_guests_session_end` never runs and closing
  the session link says nothing, so guests stay armed to a host that is gone.
- **A3. Re-hosting reuses a dying or stale broker** (M). `startBroker` returns
  early while the old thread lives, and that thread keeps the old network's
  name. An app restart also writes a new session ID, stranding guests. Found by
  reading; it fits the double group seen on 2026-12-13.
- **A4. Session Cores is made up** (S). `sessionCoreRows` lists this device's
  cores and says every device runs them, without reading `engine.<SYS>`.

Not Android enough:

- **A5. NextUI leftovers** (S). Overlay, Quick Menu Buttons, "Other NextUI
  screens", Varnish and pak install prompts, and the remove-pak page. The
  shared hints talk about paks and NextUI's extras.
- **A6. Not using the platform** (M). The nickname has a copy of NextUI's
  on-screen keyboard where the system's would do. The text is hard-coded
  English outside `strings.xml`, so Crowdin never sees it.
- **A7. No presence outside the screen** (M). No foreground service or
  notification, so Android may kill a hosted session, and there is no way to
  see or end one from elsewhere. A Quick Settings tile would be Android's
  answer to the quick menu.

Missing:

- **A8. Invitations** (M). `invite_run_handler` execs `invite.sh`, which an app
  doesn't have. It needs a call into Kotlin, and an invitation fits a
  notification or dialog.
- **A9. Internet play** (M). The engine has it; the screens are placeholders.
- **A10. 3-4 players** (S). The engine admits them; the screen shows two.
- **A11. Cores** (L). No Android build of gpSP Plus, Gambatte link, RACE,
  WonderSwan Dual, superwhizkid or ParaLLEl N64. gpSP Plus matters most: it is
  GBA with every A30 and Mini, and GBA past two players.
- **A12. 32-bit Android** (M). The engine reports every Android device as
  64-bit, tier 3, and most pinned cores are arm64 only.
- **A13. Smaller** (S each). Save backups, RetroArch host protocol,
  onboarding, and turning off the hotspot's idle shutdown.
- **A14. DS** (L). No Android DS emulator carries Netplay's radio.

### muOS

Run so far: an RG35XX H on 2606 with Pickles, hosting and joining a NextUI
Brick, in Streets of Rage 2. RetroArch on muOS has never run a session.

- **M1. Smoke suite** (M, needs T1). Link and paired cores, both runtimes,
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
