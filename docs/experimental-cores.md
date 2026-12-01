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
Build AArch64 (`tg5040`) cores via Docker and test via `probe.sh --core-path local:<core.so> --allow-any-core`:
1. **DSperate** (`ds-dsperate`): Diff patches against our DSperate build; benchmark Mario Kart DS FPS and MP timeout rate on two Bricks.
2. **mGBA Dual** (`gba-mgba-dual`): Benchmark against our `mgba_dual_libretro.so` on Mario Kart Super Circuit & Advance Wars 2 (FPS, state size, stalls, audio).
3. **WonderSwan Dual** (`wswan-mednafen-dual`): Test 2-player WS/WSC link ROMs (needs WS/WSC ROMs on Bricks); check dual-screen routing, state size, sync, FPS.
4. **NeoGeo Pocket Dual** (`ngp-mednafen-dual`): Test 2-player NGP/NGPC link ROMs; compare against Ninoh-FOX RACE.
5. **GenesisPlus Dual** (`gg-genesisplusgx-dual`): Benchmark Game Gear Gear-to-Gear link (e.g. OutRun) against our `gearsystem_link_libretro.so` (FPS, compatibility, sync).

---

## Phase 3: Ninoh-FOX Cores
Fetch/build AArch64 releases and test via `probe.sh --core-path local:<core.so> --allow-any-core`:
1. **gpSP**: Test GBA link compatibility across previously failing games; benchmark vs. `armGBA` and `mGBA Dual`.
2. **GearSystem**: Quick parity/perf check vs. our `gearsystem_link_libretro.so`.
3. **RACE (NGP)**: Test NGP link vs. `ngp-mednafen-dual`.
4. **pcsx_rearmed**: Diff against our compatibility/Spruce `pcsx_rearmed_libretro.so`; test CTR for FPS, state size, and sync improvements.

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

