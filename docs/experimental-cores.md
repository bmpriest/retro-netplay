# Experimental cores:

## handheld-link-cores:
1. DSperate: https://github.com/Squirbie/handheld-link-cores/tree/main/cores/ds-dsperate - evaluate if the patches in the repo offer additional performance gains over what we have been able to achieve
2. mGBA Dual: https://github.com/Squirbie/handheld-link-cores/tree/main/cores/gba-mgba-dual - two solutions to the same problem. evalute if there are any performance differences between my mGBA Dual and theirs
3. WonderSwan Dual: https://github.com/Squirbie/handheld-link-cores/tree/main/cores/wswan-mednafen-dual - test the implementation and evaluate it for use
4. NeoGeo Pocket Dual: https://github.com/Squirbie/handheld-link-cores/tree/main/cores/ngp-mednafen-dual - test the implementation and use?
5. GenesisPlus Dual: https://github.com/Squirbie/handheld-link-cores/tree/main/cores/gg-genesisplusgx-dual - does this perform better than our gearsystem dual?

## Ninoh-FOX:
1. gpSP: https://github.com/Ninoh-FOX/gpsp/releases - if they have patched gpSP to work for every game boy advance game, then we need to evaluate it versus armGBA and mGBA
2. GearSystem: https://github.com/Ninoh-FOX/Gearsystem/releases - I don't think this is meaningfully better than ours, but double check.
3. NeoGeo Pocket: https://github.com/Ninoh-FOX/RACE/releases - check their implementation versus handheld-link-cores'
4. pcsx_rearmed: https://github.com/Ninoh-FOX/pcsx_rearmed - are there any improvements here that would help?

## Spruce Already (not wired up):
1. N64: mupen64plus-pow2 in spruce is supposed to be the most performant. let's evaluate it for shared-screen lockstep netplay!
2. Gamate: superwhizkid was updated with game link support and the dev really wants me to add it to netplay. let's see if we can get it working and/or throw up a dual instance version
3. PSP: Spruce has ppsspp, which HAS netplay built-in. need to do some real testing to see how and what it means to wire it up to my netplay
4. DC: There are a number of flycast versions already in spruce, 

## NextUI paks and others:
1. DC: https://github.com/tyrannotorus/emulator-dreamcast-deadcast - recent emu specifically targeting trimui devices. might be more performant
2. PSP: https://github.com/tyrannotorus/emulator-deadstation-portable - recent emu again targeting trimui devices. should be more performant
3. CD: https://github.com/Helaas/Flycastrophe - Flycast but with improvements from deadcast

## armulators:
1. PSX: https://github.com/MagnominusGit/armPSX - should be a little slower than pcsx_rearmed, I believe, but might have specifics that make netplay more appealing
2. N64: https://github.com/MagnominusGit/armN64 - nintendo 64 is a mess. let's try everything and see what sticks

---

# Evaluation & Testing Plan

## Methodology & Pass/Fail Criteria

All tests run on two TrimUI Bricks (Spruce / `tg5040`, WiFi + ADB) using `Netplay-Beta` (whose hooks tear down completely on session end so release `Netplay` is never affected) and the generic core/ROM runner `testing/devbridge/probe.sh`.

For every candidate core/emulator we evaluate:
1. **Architecture**: Libretro core (can run through `netplay_shim.so` lockstep/rollback or dual-instance) vs. standalone binary (requires built-in netplay/ad-hoc or custom wrapper/hook).
2. **Solo Baseline**: Does it boot on Brick (`tg5040`) and hold playable FPS solo?
3. **Serialization & Determinism** (libretro cores):
   - Does `retro_serialize_size()` return a non-zero, bounded state size?
   - Does `retro_serialize()` / `retro_unserialize()` succeed without crashing, corrupting GPU/GL state, or taking prohibitive time?
   - Do two Bricks agree on checkpoints (zero desyncs over 30-60s of 2P input)?
   - Can it sustain playable FPS under lockstep (and is state size small/fast enough for rollback)?
4. **Built-in / Link Netplay** (standalone or link cores):
   - How are host/guest IPs, ports, and ad-hoc server configured?
   - Does a 2-Brick session connect and play cleanly over WiFi / ad-hoc?
   - What hook/wrapper is needed to wire it into Netplay's session lifecycle?
5. **Verdict**: `Viable (wire up)` / `Viable with caveats` / `Not viable (reason)`.

---

## Phase 1: Spruce Already (Available on Bricks Now)

### 1A. N64
- **On-device ROMs**: `Mario Kart 64 (USA).zip`, `Super Smash Bros. (USA).zip`, `Bomberman 64 (USA).zip`, `Dr. Mario 64 (USA).zip`, `Star Fox 64 (USA) (Rev 1).zip`, `Pokemon Puzzle League (USA).zip`.
- **On-device cores/emulators**:
  1. `mupen64plus-pow2` (`/mnt/SDCARD/Emu/N64/pow2/mupen64plus`) — **standalone** binary. Check binary flags/plugins/built-in netplay support (e.g. mupen64plus netplay plugin or lack thereof) and solo FPS. Since it is standalone, it cannot use `netplay_shim.so` directly unless a libretro core or mupen64plus netplay plugin exists.
  2. `armn64` (`armn64_libretro.so`, already in `cores64`!) — **libretro**. Test via `probe.sh --arm wifi --allow-any-core --core armn64` with `Mario Kart 64 (USA).zip` and `Dr. Mario 64 (USA).zip`. Measure state size, sync agreement, FPS, stalls.
  3. `km_ludicrousn64_2k22_xtreme_amped` (`km_ludicrousn64_2k22_xtreme_amped_libretro.so`) — **libretro** (Spruce's default N64 core on Brick). Same `probe.sh` test.
  4. `mupen64plus_next` (`mupen64plus_next_libretro.so`) — **libretro**. Same `probe.sh` test (watch for GL context + serialize stability).
  5. `parallel_n64` (`parallel_n64_libretro.so`) — **libretro**. Same `probe.sh` test.

### 1B. Dreamcast (DC)
- **On-device ROMs**: `Dead or Alive 2.cdi`, `Power Stone2.chd`, `SoulCalibur.cdi`.
- **On-device cores/emulators**:
  1. `Flycast-libretro` (`flycast_libretro.so`) — **libretro**. Test via `probe.sh --arm wifi --allow-any-core --core Flycast-libretro` with `SoulCalibur.cdi` / `Power Stone2.chd`. Check state size (DC has 16MB RAM + 8MB VRAM + 2MB sound RAM -> huge states!), serialize time, GL safety, FPS, sync.
  2. `Flycast2024-libretro` (`flycast2024_libretro.so`) — **libretro**. Same test, compare FPS & state sync.
  3. `Flycast2021-libretro` (`flycast2021_libretro.so`) — **libretro**. Same test, compare FPS & state sync.
  4. `Flycast-standalone` (`/mnt/SDCARD/Emu/DC/flycast`) — **standalone**. Inspect for built-in GGPO / LAN netplay config options and solo FPS.

### 1C. PSP (PPSSPP)
- **On-device ROMs**: `Burnout9.cso`, `Wipeout Pure.CSO`.
- **On-device emulator**: `PPSSPPSDL_TrimUI` (`/mnt/SDCARD/Emu/PSP/PPSSPPSDL_TrimUI`) — **standalone**.
- **Evaluation steps**:
  1. Inspect `ppsspp.ini` network/ad-hoc settings (`EnableNetwork`, `proAdhocServer`, `EnableAdhocServer`, `MacAddress`, `PortOffset`, `EnableWlan`).
  2. Verify two Bricks can connect in multiplayer (e.g. `Wipeout Pure` Ad Hoc / `Burnout`) with Host running `EnableAdhocServer = True` + `proAdhocServer = <host_ip>` and Guest running `EnableAdhocServer = False` + `proAdhocServer = <host_ip>` (and distinct MAC addresses!).
  3. Document what a Spruce `psp-hook.sh` + `psp-shadow.sh` wrapper would need to patch/restore `ppsspp.ini` cleanly per session.

### 1D. Gamate (`superwhizkid`)
- **On-device core**: `superwhizkid_libretro.so` (already in `cores64` and `cores`).
- **Blocker**: No Gamate ROMs or BIOS (`gamate_bios_umc.bin` / `gamate_bios_bit.bin`) on devices yet.
- **Evaluation steps** (once test ROMs + BIOS are added):
  1. Inspect `superwhizkid_libretro.so` symbols/options for game link support (netpacket / serial / TCP).
  2. Test via `probe.sh --arm wifi --allow-any-core --core superwhizkid`, and assess whether dual-instance or netpacket link is cleaner.

---

## Phase 2: `handheld-link-cores` (Squirbie)

**Review 2026-12-01** (repo `db00c5f`, release 2026.11.24.2; prebuilt aarch64 `.so` per core, tested by them on RG35XX Pro / KNULLI with stock RetroArch netplay):

| Their core | Ours | Verdict |
|---|---|---|
| `gba-gpsp-rfu` (3 patches on gpSP `5819380`) | gpSP `5819380` + `gpsp-001/002/003` (disconnect, 16-slot queue, version tag) | **Theirs is stronger; adopt.** Same base. 128-slot ring queue instead of a shifting array, the guest reports its queue depth in the ACK so the leader paces itself, DISCONNECT applied after queued packets, packets accepted only from the current peer, guest packet length checked (stock copies into a 16-byte slot unchecked), and `netpacket_poll_receive` once per 1/8 frame instead of every CPU event (606 -> 8 calls/frame). Netpacket layout and "gpSP v1.0" unchanged, so mixed pairs still link. Needs a FireRed/LeafGreen wireless trade test on the Bricks. |
| `gb-gambatte-link` (netpacket transport + timing) | our fork `bmpriest/gambatte-libretro` (TCP GB Link, and `gambatte-dual`) | **Take the two core bug fixes:** (1) `Memory::updateSerial` re-shifts the top bits of the incoming byte when the game reads SB/SC/IF mid-transfer (0x20 arrives as 0x08; Yu-Gi-Oh! DM1 handshake) - our fork has the same code; (2) `GB::reset()` with the boot ROM mapped loses the cartridge (we force the boot ROM off in sessions, so lower priority). Their per-byte timing rules and GBC infrared (Mystery Gift, Pinball scores) are worth a look for gambatte-link. |
| `gba-mgba-dual` (19 patches on mGBA `7a12d6d`) | `mgba_dual` (our frontend + 2 patches on the same `7a12d6d`) | **Port the mGBA-internal fixes.** Bit-exact state restore and cooperative lockstep (from tangobattle), the int32 cycle wrap after ~128 s, audio state round trip, link pins (RCNT) restored on load (without it resyncs kept failing their CRC: 490 resends in 5 min -> 0), link timing so either player can open the link menu first. Plus features: per-player saves, paired editions (Rockman EXE 5 Blues/Colonel), single-pak 2P without a cartridge. Their core reports "mGBA Dual" (our shim takes that for our dual-ABI core) and needs `mode=netplay` + `/tmp/hb_dual_screen`. Device A/B not done (guest radio, below). |
| `gg-genesisplusgx-dual` | `gearsystem_link` (Gearsystem 3.9.25) | Ours already runs OutRun VS at 60 fps. Theirs models the UART serial + NMI as well as the parallel port, line-stepped; possibly more games, not measured. Device A/B not done. |
| `ds-dsperate` (v3.0.3 + one stacked patch) | spruce's DSperate 4.x (upstream merged our VCOUNT, join retry, late begin, LAN timeout) and theirs' IPC FIFO fix; 4.0 has fsync saves | **Still new to us:** socket-aware idle wait between slices, an optional "horizon" so the guest runs ahead, the wireless 8 us timer stepped in batches while linked, ENet throttle pinned at 32/32, a wider stale-frame window, 3-player mesh, same-game groups, host recovery, Download Play guest fixes. They claim MKDS 58-59 fps on an H700 class device; ours measured 52-54 after VCOUNT. The idle/timer items target the per-exchange lockstep wait we measured as our residual. |
| `ngp-mednafen-dual`, `wswan-mednafen-dual` | none | New link systems for us (Card Fighters SNK vs Capcom, etc.). |
| `arcade-mame2003-plus`, `arcade-fbneo`, `msx-bluemsx`, `dos-dosbox-pure-ipx`, `nes-fceumm-mapper14` | none / not in sessions | Netplay-state completeness fixes (MAME scheduler/timers/IRQs in states; FBNeo EEPROM in, Taito F3 4.8 MB -> 0.63 MB; blueMSX repeatable states). Useful if those systems join shared-screen lockstep. |

**DSperate A/B 2026-12-01** (two Bricks, ad hoc, host `wlan0` down for each race: with it up the XR829 radio stormed and a race logged 695 MP timeouts; down, ping 2-24 ms, 0% loss). Mario Kart DS, `spruce-dsp-mkds.test`, 2 runs per build, alternated; spruce's DSperate v4.1.0 with Netplay's 50 ms ad hoc budget vs handheld-link-cores' patched v3.0.3 through the shadow's `/tmp/netplay/override-dsperate` hook with its recommended `DSPERATE_MP_HORIZON=1 DSPERATE_MP_TIMEOUT_MS=400`. All 4 passed.

| | spruce v4.1.0 (run 1, 3) | handheld-link-cores (run 2, 4) |
|---|---|---|
| Race speed (in-game timer / wall clock, race start to 60 s) | 94.4 %, 93.1 % (~56 fps) | **99.0 %, 98.5 %** (~59 fps) |
| Host time waiting on the guest (session) | 51.7 s, 55.0 s | 46.1 s, 48.8 s |
| Guest time waiting (session) | 28.9 s, 30.4 s | 35.2 s, 36.0 s (the horizon lets it run ahead, then wait) |
| MP timeouts host / guest | 10/16, 7/12 | 0/1, 0/2 (400 ms budget, not comparable) |
| Audio queue ran dry (host / guest) | 693/670, 834/826 | **113/128, 121/113** |

Theirs holds full speed in the race and has ~6x fewer audio dropouts. The likely causes, from their patch: `hbmp` (the idle wait wakes on the socket, plus the horizon), `hbwifi`/`hblink` (the wireless 8 us timer stepped in batches while linked), and `hbaud` (the display-matched frame limiter stays on during link play so the audio queue does not run dry). None of these are in upstream DSperate 4.2. Worth porting to DSperate upstream one at a time with this A/B.

Device runs 2026-12-01 (two Bricks, ad hoc): armGBA Together, Mario Kart Super Circuit 2-P VS race, **57-58.5 fps**, 2-5% stalls (the run meant for our mGBA Dual: the session routed MKSC to armGBA Together, so `spruce-core.sh set ... mgba` no longer selects the paired mGBA). Gearsystem link OutRun reached the grid on both (guest grid reference missed by 18, a reference issue). Squirbie's mGBA Dual and GPGX GG Dual runs never started: the guest Brick's XR829 radio went into its TXRX_WRN state and could not find the ad hoc network 6 times in a row.
Build AArch64 (`tg5040`) cores via Docker and test via `probe.sh --core-path local:<core.so> --allow-any-core`:
1. **DSperate** (`ds-dsperate`): Diff patches against our DSperate build; benchmark Mario Kart DS FPS and MP timeout rate on two Bricks.
2. **mGBA Dual** (`gba-mgba-dual`): Benchmark against our `mgba_dual_libretro.so` on Mario Kart Super Circuit & Advance Wars 2 (FPS, state size, stalls, audio).
3. **WonderSwan Dual** (`wswan-mednafen-dual`): Test 2-player WS/WSC link ROMs (needs WS/WSC ROMs on Bricks); check dual-screen routing, state size, sync, FPS.
   - **Result 2026-12-01 (release 2026.11.24.2, `1.9-os4`, md5 `53e2b57d`, two spruce Bricks ad hoc, host `wlan0` down):** works through our shared-screen lockstep unchanged (session `mode=netplay`, `/tmp/hb_dual_screen` 1P on the host, 2P on the guest). Guilty Gear Petit 2: VS -> "つうしんたいせん ... YES" on both -> linked character select (host cursor 1P, guest 2P) -> Sol vs Ky, 60 s of random input. **59.7-60.0 fps, 0-4 frames stalled per 10 s, rollback on at delay 1** (3-16 rollbacks per 10 s, 1-2 frames deep), every check in sync to frame 12,600; one resync, the start-up equalisation at frame 0. State 272 KB; two WonderSwans cost ~6.6 ms a frame on the Brick (run), replay ~6.8 ms per 10 s window's worth. Not tried: Guilty Gear Petit 1, Tetris (the other WSC ROMs on the Bricks).
   - To wire up: a WS/WSC engine row for `mednafen_wswan_dual` (shared screen), and the screen by role: host `1P`, guest `2P` (`wswan_dual_screen` / `ngp_dual_screen`, as `gearsystem_link_local_view` sets Gearsystem's). Done in the shim (`hlc_dual_local_view`, by exact `library_name` "Beetle WonderSwan Dual" / "Beetle NeoPop Dual", shared screen only; also forces `*_dual_link` on): checked on the Bricks with no `/tmp/hb_dual_screen` and no `mode=` line, host shows 1P and guest 2P, in sync. A `/tmp/hb_dual_screen` file still overrides it on WonderSwan. Their KNULLI save hooks (guest own save, pair games) are not needed for a first version.
4. **NeoGeo Pocket Dual** (`ngp-mednafen-dual`): Test 2-player NGP/NGPC link ROMs; compare against Ninoh-FOX RACE.
   - **Result 2026-12-01 (release 2026.11.24.2, `1.2-os5 os5rtc`, md5 `91b8d251`, same rig):** works through shared-screen lockstep unchanged. SNK vs. Capcom: The Match of the Millennium, VS MODE -> ONE VS -> style -> characters -> a linked fight on both, 60 s of random input. With the host's `wlan0` down: **59.6-59.8 fps, 0-2 frames stalled per 10 s, delay 3, every check in sync to frame 8,700**. Rollback turns itself off: two NGPs take ~9.2 ms a frame and a state load ~8.5 ms, so a replay does not fit ("no time to replay"); the switch to lockstep costs one planned resync. State 393 KB. (A first run with the host's `wlan0` up: p95 RTT 147 ms, delay raised 3 -> 10, 2-12% stalls before it settled.)
   - Button note for tests: on the Brick, A is the NGP's B (cancel) and B is the NGP's A (confirm).
5. **GenesisPlus Dual** (`gg-genesisplusgx-dual`): Benchmark Game Gear Gear-to-Gear link (e.g. OutRun) against our `gearsystem_link_libretro.so` (FPS, compatibility, sync).

---

## Phase 3: Ninoh-FOX Cores
Fetch/build AArch64 releases and test via `probe.sh --core-path local:<core.so> --allow-any-core`:
1. **gpSP**: Test GBA link compatibility across previously failing games; benchmark vs. `armGBA` and `mGBA Dual`.
   - **Result 2026-12-01 (gpSP Plus v1.2.1-cable_link-c240340, release `gpsp_plus-linux-aarch64.zip`, two Bricks ad hoc):** works over our link path once the shim accepts its packets. Its "dual cable" runs both players' GBAs on each device and sends only buttons over netpacket, with its own delay, time sync and a memory hash check every 2 s. It sends its starting state in 16 KB chunks, which the shim refused (2 KB cap: "refusing to send 12278 bytes"), so the link never came up. Fixed with `NPF_BIG_PACKETS` (feature bit 5: CMD_DATA up to `NETLINK_MAX_DATA` 20 KB, packets queued at their own size; a peer without the bit still gets the old cap, `link.sh` covers both). Then `testing/devbridge/gpspplus-mkart.test` (armGBA Separate's flow and references) PASSED: Mario Kart Super Circuit Multi-Pak link, every menu step on both, a 2-P VS race on Peach Circuit (host Mario 1st, guest Yoshi 2nd), **59.9 / 60.2 fps**, ~12,000 link packets each way, 0 dropped.
   - **RFU merge 2026-12-01:** gpSP Plus already carries its own RFU fixes (32-slot queue, stale empty-answer skipping, one host packet per frame on the client, waiting for a steady client's late answer, polling every 4096 cycles, length checks), so Squirbie's v3 patches do not apply. `cores/patches/experimental/gpsp-plus-rfu-from-hlc.patch` (on `c240340`) adds what v3 has and gpSP Plus lacks: peer client-id checks on DISCONNECT/HOST_SEND/CLIENT_SEND/ACK, a DISCONNECT applied after the packets queued before it, the client's queue depth in its ACK ('Q' tag in the spare word, ignored by older builds) with the host holding an exchange while a not-yet-answered client reports more than 10, and the arm64 cache-sync sequence. Builds clean for aarch64 (Debian 12 cross gcc, same warnings as stock). Not yet run on devices: the guest Brick was rebooted and is off adb, and no Brick has a GBA Pokémon save that reaches the Union Room.
   - Notes: it reports `library_name` "gpSP", the same as stock gpSP, so the shim and RetroArch (config/gpSP/gpSP.opt) cannot tell them apart; the session's `gpsp_serial=auto` picks the dual cable for any game without an RFU/Pokemon/Advance Wars mode. Every device in a session needs the same build (the core checks and refuses otherwise). Different ROM dumps are found in the ROM folder and run as the other player's GBA.
2. **GearSystem**: Quick parity/perf check vs. our `gearsystem_link_libretro.so`.
   - Notes 2026-12-01 (not run): release 3.9.24-dual_link-6061747e uses the same dual-link design as gpSP Plus (both Game Gears on each device, buttons over netpacket); the latest release adds rejoin without restarting netplay and held sound while waiting.
3. **RACE (NGP)**: v2.16-dual_link-08f40c7, same dual-link design and the same rejoin/sound fixes.
   - **Result 2026-12-01 (release `race-linux-aarch64.zip`, two spruce Bricks ad hoc, host `wlan0` down):** works over our link path. Its `ngp_link.c` is adapted from Squirbie's `hb_link.c` (same serial-0 + BIOS COM HLE, nearly line for line); the difference is the netplay design: each device runs both NGPs and only buttons cross (the gpSP Plus / Gearsystem scheme, from Gearsystem's dual link), with its own delay, frame alignment and a hash of both machines every 120 frames. SNK vs. Capcom, same flow and 60 s fight: **59.8-60.0 frames/s with ~9 of 600 held by the core (~59 game fps, 1.5%), 2 frames of delay, 1 packet a frame, 0 dropped, no "went out of sync"**.
   - Shim changes (experimental worktree): RACE takes the link path by its exact `library_name` "RACE" (`core_wants_link`; a RACE without the dual link has no netpacket interface); `link pacing` lines now end with "N held by the core" (frames a link core repeats while it waits, video_refresh without data); core OSD messages are logged as `core message:` during a session. `link.sh` passes.
   - Same-frame tie (a game behaviour, not RACE's): if both players confirm ONE VS within 1 frame of each other, both consoles wait on that screen forever. Reproduced on a PC with RACE's own `tools/dualtest` (press offset 0-1 frames: stuck; 2, 3, 4 frames and more: STYLE SELECT); the first device run hit it. Squirbie's core runs the same game code and serial model, so it should tie the same way; Squirbie notes the same for Sennou Millennium (WS). Tests must stagger confirms (~1 s).
   - **Resync 2026-12-01** (`cores/patches/experimental/race-dual-resync.patch`, build `v2.16 adc0ae2`): a failed check no longer ends the link. The host sends both machines (state + flash) at a frame a second ahead and the client runs on from them; three resyncs within 30 s still end it. Bricks: a normal SvC fight 59.8-60.0 calls/s, 5-8 of 600 frames held (~1%), 2 frames of delay; with the fault switch at boot (`/tmp/netplay/override-core.env` GEARSYSTEM_DUAL_FAULT=1) "out of sync, resyncing" -> "back in sync" in 1.1 s (the guest held 15 frames in that 10 s), then the fight in sync. With rejoin (already in 08f40c7) and its own checks, RACE has what Squirbie's core got from our shim, at 2 frames of delay instead of 3 and a fraction of the CPU. **Chosen for NGP.**
   - **RACE vs Squirbie's NGP Dual:** both link SvC and play at full speed. RACE: lower delay (2 vs 3), no rollback needed, tiny traffic, each player's own save/ROM, but no recovery (a hash mismatch ends the link), GPLv3 combined core, and a different emulator from spruce's default (`mednafen_ngp`; spruce also ships stock `race`, which the dual build replaces). Squirbie's: our resync/rejoin/check machinery, Beetle accuracy, but ~9 ms a frame on the Brick, so lockstep only and a 393 KB state for every resync. Not compared: games that use the BIOS's own serial handlers (Pocket Tennis, Tsunagete Pon, Magical Drop) or Card Fighters' Clash pairs.
4. **pcsx_rearmed** (`netplay_miyoomini` branch, r26-netplay-34ed2c8d, 3 commits on upstream): an input-only lockstep inside the core over netpacket for RetroArch on the Miyoo Mini (both reset, host's memory cards, RAM compared every 2 s, link cut on a mismatch, no savestate resync). Our shim already does lockstep with resyncs for any core, so the core adds little for us; two details worth checking in ours: it turns off the dynarec compile thread and frameskip for determinism, and loads `romw.bin` first for every region.

---

## Phase 4: NextUI Paks & Other Standalone / Libretro Emulators
1. **Deadcast (DC)** & **Flycastrophe (DC)**: Build/deploy for `tg5040`; compare solo FPS & netplay/serialization viability against Spruce Flycast builds.
2. **Deadstation Portable (PSP)**: Build/deploy for `tg5040`; check if PPSSPP ad-hoc netplay is preserved and compare FPS against `PPSSPPSDL_TrimUI`.

---

## Phase 5: Armulators
1. **armPSX**: Build/test vs. `pcsx_rearmed` on CTR (state size, determinism, rollback speed, FPS).
2. **armN64**: Already present in Spruce `cores64` — evaluated in Phase 1A, plus check upstream `MagnominusGit/armN64` for newer commits/fixes.

---

# Phase 1 Live Results (2x TrimUI Brick, Spruce `tg5040`, WiFi)

| System | Core / Emulator | Type | State Size | Result | Verdict & Next Action |
|---|---|---|---|---|---|
| **N64** | `armn64` (`v1.5`, release .so) | Libretro | 5.56 MB (expansion `auto`) **Vulkan renderer** (`armn64_renderer = "vulkan"`, 2026-12-01): 2P VS race **58.5 fps**, 0 desyncs, guest stalled 0-1%; 1P 53-57 fps, but two 1P runs each had one desync at frame 300, fixed by the resync, then in sync. Three 2P Vulkan races: 58.7, 55.1, 54.8 fps; each had one desync at frame 300 (same hashes for the same options, so deterministic), fixed by the resync, then 118+ checks in sync. On Vulkan, Threaded RSP (51.3, 53.2) and Fastest accuracy (54.4) do not help. Netplay sessions now run armN64 on Vulkan on both sides (shim `builtin_session_options`, whatever the .opt says). | **In lockstep with 1.5.** 2026-11-30, ad hoc, whole-state checks: 0 desyncs over 3,834 frames, host and guest saves byte-identical at frames 300/1500/3600, ~51-55 fps, guest stalled 0-5%. Then a 2P VS race (Luigi Raceway, split screen) from `cores64` with host-decided options: 0 desyncs, 17 checks over 5,057 frames, both screens identical; the race runs 32-34 fps on both (the core's split-screen speed, few stalls). The guest took the host's 30 armN64 options (its Expansion Pak differed). 1.4.1 for comparison: the two Bricks had different .so builds (both say 1.4.1); with one build it desynced at every check - one renderer byte (core+0x504e18) differed in the state and RDRAM kept changing after serialize (renderer threads). 1.5 fixes both (its notes: identical states, exact netplay with Renderer Threads). | **Viable.** Use 1.5 on both devices (1.4.1 states don't load in 1.5). Installed in `cores64` on both Bricks (1.4.1 kept as `.1.4.1.bak`); armN64 options are host-decided in the shim. Analog sticks synced (`NPF_ANALOG`, 2026-11-30): the guest's stick (an `ABS_X` written into the Brick's pad node; armN64 has no remap) turned Luigi on both screens while the host's Mario went straight, 0 desyncs over 3,995 frames. |
| **N64** | `km_ludicrousn64_2k22_xtreme_amped` | Libretro | 16.79 MB | Frame-0 `retro_serialize()` refusal was real (shim runs no core frame before the first sync). Fixed in the shim: one priming frame, then initial sync works (ad hoc, 2026-11-30). Then DESYNC at every check, including frame 0 straight after the load, ~53-59 fps. | **Syncs, does not stay in sync.** Next: dump check states to see whether it is real divergence or state noise. |
| **N64** | `mupen64plus_next` (`2.6-GLES3`) | Libretro | 16.79 MB | Gemini's only run used the old 16 MB cap (size limit, not serialize). With the 64 MB cap + priming: 1 priming frame on each side, host saves, then hangs applying the state to itself - main thread blocked on a `sem_timedwait` inside the core (its serialize/unserialize switch into the emulation thread). Hangs on quit (SIGKILL); guest aborted on exit (`corrupted double-linked list`). | **Not viable as is.** Next: find why `retro_unserialize` right after `retro_serialize` blocks. |
| **N64** | `parallel_n64` (`2.0-rc2`) | Libretro | 16.79 MB | With the 64 MB cap + priming (1 frame each side): initial sync, then **60/60 checks in sync, 0 desyncs, ~59 fps** over 3,140 frames, Mario Kart 64 to Game Select on both Bricks (ad hoc, 2026-11-30). | **Most promising N64 core.** 1P race (Mario GP, Luigi Raceway) in lockstep, 2026-11-30: 0 desyncs, 17 checks over 4,945 frames, 52-59 fps. **2P VS race in sync with analog sync**: spruce's ParaLLEl N64 remap puts the Brick's D-pad on the left stick (A/X/R2/Select on the right stick); host D-pad drove the menus, guest D-pad steered Luigi, both cores read each player's stick, 0 desyncs, 14 checks over 4,023 frames, 52-60 fps. Before analog sync the shim zeroed that stick, so the menus did not move. One Start reaches Game Select (it boots faster than armN64). |
| **N64** | `mupen64plus-pow2` (`2.6.0`) | Standalone | N/A | `mupen64plus-ui-console` binary; exposes libmupen64plus `ConfigSendNetplayConfig` / `ConfigReceiveNetplayConfig` symbols but has no built-in netplay CLI/frontend and cannot use `netplay_shim.so`. | **Not viable** without a custom netplay frontend/plugin (like simple64/RMG). |
| **DC** | `Flycast-libretro` (`v2.6`) | Libretro | Dynamic: 27.5 → 36.2 → 69.7 MB | Dynamic `retro_serialize_size()` grows mid-session; ~1s per serialize; `apply_core_state` rejected `36173946/69728410` mismatch. | **Not viable** for shim lockstep. |
| **DC** | `Flycast2021-libretro` (`v1.2`) | Libretro | 0 at handshake | Reported `serialize_size=0` at handshake and stalled 18+ s booting `SoulCalibur.cdi`. | **Not viable** for shim lockstep. |
| **DC** | `Flycast-standalone` | Standalone | N/A (built-in GGPO) | Binary has **built-in GGPO rollback** (`/src/core/network/ggpo.cpp`) controlled by `/mnt/SDCARD/Saves/flycast/emu.cfg` (`[network]` `GGPO`, `ActAsServer`, `server`, `GGPODelay`, `EnableUPnP`). Both Bricks booted into `"Starting Network..."` GGPO handshake. | **Promising (wire via standalone hook)**: needs a `dc-hook.sh` / `dc-shadow.sh` wrapper (like `nds-hook.sh`) to patch/restore `emu.cfg` and simultaneous 2-Brick gameplay verification. |
| **PSP** | `PPSSPPSDL_TrimUI` | Standalone | N/A (built-in Ad-Hoc) | Config at `/mnt/SDCARD/Saves/.config/ppsspp/PSP/SYSTEM/ppsspp.ini` (seeded from `ppsspp-Brick.ini`). Built-in Ad-Hoc server (`EnableWlan`, `EnableAdhocServer`, `proAdhocServer`, `PortOffset`). **Critical finding**: Spruce ships every Brick with the identical hardcoded `MacAddress = b4:1a:14:c1:be:a3`, which breaks PPSSPP Ad-Hoc between two Bricks unless rewritten to a unique per-device MAC. | **Viable (wire via standalone hook)**: needs a `psp-hook.sh` / `psp-shadow.sh` wrapper to patch `EnableWlan`, `EnableAdhocServer`, `proAdhocServer`, unique `MacAddress` (from `wlan0`), and `NickName`, restoring on exit. |
| **Gamate** | `superwhizkid` | Libretro | TBD | Core present in `cores64` and `cores`, but no Gamate ROMs or BIOS (`gamate_bios_umc.bin` / `gamate_bios_bit.bin`) are on the Bricks yet. | **Pending ROMs + BIOS**. |


## Three players (2026-12-01)

First 3-device session, over ad hoc: host Brick (1c00) with its AP, guests the other Brick (2c00) and the spruce RG35XXH (.44, Netplay-Beta copied from the Bricks plus h700 builds, power save off). Build ef7e9f3 (roster, sessions that grow to 3-4 players). Nothing overridden: the session grew to players=3 as the RG joined (the Brick guest picked it up in its pre-game sync), the engine table chose armGBA Together, and the host assigned the RG slot 2.
- Mario Kart: Super Circuit: the Multi-Pak link screen showed three GBAs (P1/P2/P3 on their own devices), CHOOSE A GAME "3-P", characters Wario/Toad/Yoshi, a 3-player Battle, 60 s of random driving on all three.
- 52.8-58.7 fps on all three (each runs all three GBAs), 2-12% of frames stalled per 10 s, input delay 5 (14 at the handshake, lowered as it measured). Both guests in sync at every check (332 and 340); one resync, the start-up one.
- Rig: the RG leaves house Wi-Fi when it joins, and it is not on ADB; it was reached by `adb forward` to the host Brick plus a small TCP relay there (spruce's 64-bit Python under spruce/flip) to the RG's ad hoc address, with key login end to end.
- Seen: armgba_link_players=2 is still forced from the two-player option agreement before the profile raises it to 3 (works, but the agreement should not send it); the shim's "both players use the standard pad on ports 1-2" message is two-player wording; the handshake's first delay (14) is high.

Same rig, gpSP Plus (v1.2.1-cable_link-c240340 release, through the override-core files on all three) after the profile_players change (: gpsp_cable_players from the session's player count on the link path). Netplay relays each guest's packets to the other through the host (multi-peer netlink).
- gpSP Plus waited "Cable Link: waiting for players (2/3)" until the RG's game opened, then "3 GBAs connected (3 frames of delay)".
- MKSC: Multi-Pak link P1/P2/P3, VS 100cc, Mario/Toad/Yoshi, Peach Circuit, 60 s of driving; positions agree across the three screens.
- RetroArch at 60 calls/s on the Bricks (63 on the RG), of which the core held 20-57 per 600 on the Bricks and 45-76 on the RG waiting for buttons (~54-58 game fps); ~1,100 link packets per 10 s each, 0 dropped; no out-of-sync from its own RAM checks.
- Against armGBA Together's run (52.8-58.7 fps, 2-12% stalls) about the same speed and 3 frames of delay instead of 5. Both run all three GBAs on every device (gpSP Plus's "dual cable": its own GBA and hidden copies of the others', same ROM everywhere). CPU per frame was not measured for either; gpSP's dynarec suggests gpSP Plus is lighter, unconfirmed.

Same rig, shared screen: Super Bomberman 2 (SNES, Supafaust, one console on every device) after fd3c0c2 (3-player fixes) and 2491f80 (Supafaust multitap). Nothing overridden; the session chose Supafaust for SFC.
- The shim plugged the Super Multitap (supafaust_multitap=port2) and the standard pad on ports 1-3; the game's Battle setup listed four MAN slots (player 4 set to COM). Battle, stage 1, three humans and a COM, 60 s of random input from all three; the screens agree.
- 51-58 fps on all three; 12-14% of frames stalled while the input delay sat at 3, 3-5% at 9. The starting delay was 9 (p90 133 ms over 12 round trips, the link to the RG). The delay then moved 9 -> 6 -> 9 -> 3 -> 9: the adaptive delay lowers it when the link looks calm and raises it again as the RG's link spikes. Lockstep only (rollback is two players).
- Both guests in sync at all 268 checks; no resync after the start-up one.
- The RG's first join failed ("could not find netplay-FMAM", 5 attempts): it looked for the network name of an earlier arming attempt; a second join found netplay-KHAD at once.
