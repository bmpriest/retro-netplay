# Known issues

Bugs and limits found and not yet fixed. What is planned is in [upcoming.md](upcoming.md); what works today is in
[features.md](features.md). Remove an entry when it is fixed.

## Sessions and networks

- **A guest left off house Wi-Fi after an ad hoc session** (NextUI,
  RG35XXH, 2026-12-10): once in eight sessions its log said "restored wifi via
  saved supplicant command", but it had no house address until Wi-Fi was
  turned off and on. Not reproduced yet.
- **Mini Flip hosting: one radio for house Wi-Fi and the AP**: any bulk
  traffic on the Flip's house link (test screenshots, SSH) takes Flip-A30 ad
  hoc pings from 2-30 ms to 0.6-2.5 s; lockstep stalls, then "peer lost". The
  Ad Hoc Network Switch avoids it, but then the Flip is out of reach for tests.

## Invitations

- **NextUI DS invitations**: DSP.pak and NDS.pak start their emulators
  without MinArch, so a DS game on NextUI sends no invitation, and a spruce
  host's DS invitation finds no `Roms/NDS` on NextUI. Set aside 2026-12-04.
- **Invitations without Varnish on NextUI** and **Vulkan on TrimUI**: set
  aside 2026-12-04.

## Internet play

- **A forged REPLY can refuse a joining guest** (found by fuzzing the pipe,
  2026-11-28): a third party who knows a joining guest's address and sends it
  a REPLY first makes it give up with "passkey refused". It does not let
  anyone in. A guest could instead wait out its timeout for a REPLY that
  verifies, at the cost of telling a player with a wrong passkey only then.
  (The host's half, a forged CONFIRM ending a real guest's pairing, is fixed:
  the host takes a CONFIRM only from the address its HELLO came from.)
- **Known limits, left as they are**: an internet host serves one connection
  at a time, so a second arming while a guest's link is up gets "no room"; the
  LAN link listener takes a link from any device on the network; a guest on a
  very lossy link can lock a room in about two joins (decided: such a link
  would not play well anyway).
- **Internet rooms past two players.**

## Checks and state

- The state hash needs a volatile-field exclusion list before it can be trusted
  for RTC cartridges (Gambatte writes the host clock into state at power-on).
- `CORE MISMATCH` folds in `library_version`, so builds differing only in flags
  are reported. Reported, never enforced.

## Systems and cores

- **An upstream DSP.pak opens one controller.** DSperate from v3.5.0 carries
  Netplay's LAN fixes but not patches 0102/0106 (every controller, the
  virtual pad's numbering). Players are unaffected; DevBridge's virtual pad on
  H700 presses other buttons, so the rig cannot drive DSperate on the RG
  (2026-12-10).
- **PlayStation across architectures**: same-architecture play works (with
  `drc_thread` off, which the shim forces). A 32-bit PCSX against a 64-bit
  one desyncs from frame 0, so such a session plays PS offline (v1.3.0).
  SwanStation's builds agree across word sizes but are too heavy for the
  Miyoo Mini family.
- **A30 SNES margins**: 2.1x realtime headless on an ordinary ROM; SuperFX and
  SA-1 games are untested.
- **Limited Extras coverage**: 32X, Sega CD, SG-1000, SMS, Game Gear and FDS.
  Supafaust now has scripted Spruce shared-screen coverage.
- **DraStic frame phase**: DraStic keeps a random frame phase against its
  peer, the problem DSperate's VCOUNT patch fixed
  ([nintendo-ds/drastic.md](nintendo-ds/drastic.md)).
- **DS**: Pokémon (Union Room, trading) untested; DraStic on the A30
  (ARMv7) has no radio hook.
- **spruce's arqGBA does not play NextUI's armGBA**: arqGBA is armGBA
  renamed, but arqGBA 2.4 and armGBA 2.1 are different builds. With the
  identity check relaxed for a test, armGBA crashed loading arqGBA's state
  at the first resync (spruce Brick against RG35XXH, 2026-12-13). They are
  separate engines, so such a session plays GBA links on mGBA Dual or gpSP
  Plus. Closing it: ship the same arqGBA build on NextUI.
- **armGBA 2.1 Game Boy checks see one console only**: armGBA 2.1 runs GB
  and GBC on its own armGB core, whose state does not save back as the same
  bytes after a load though the game is the same (rbprobe: game memory equal
  at every check, the state at none). Whole-state checks then failed at
  every checkpoint and a Together session disconnected after four resyncs
  (RG35XXH and spruce Brick, 2026-11-28). The shim now compares game memory
  for armGBA on a Game Boy cartridge (`check_by_memory`), but in Together mode
  armGBA exposes only the first console's work RAM and cartridge RAM, not the
  second's (`0x200 | id` is 0), so the second console is checked only through
  what it sends the first over the link. Decided 2026-11-28 to keep this.
  Closing it: leave the bytes that change after a load out of the
  whole-state hash (dump them with `/tmp/netplay-dump-checks`), or have
  armGBA expose the second console's memory as Netplay's Gambatte and
  Gearsystem builds do. GBA on armGBA loads exactly and keeps whole-state
  checks. rbprobe's `ROLLBACK-OK-RAM` for armGBA Together carries the same
  gap.
- **Onion vs spruce 32-bit share no PCSX**: the Onion zip ships the main
  armv7 compatibility set (PCSX r25 febf224) and the spruce zip the spruce32
  set (228c14e), and RedOnion's and spruce's own RetroArch cores differ too.
  A Mini Flip (Onion) with an A30 logs "installed builds differ and no common
  compatibility core is enabled" for `pcsx_rearmed` and would play PS on two
  different cores. Found 2026-12-05; the rig worked around it by copying the
  febf224 build onto the A30. Check the other compat cores for the same split.
- **armN64 1.5 on Vulkan**: faster than ParaLLEl N64 (55-58 fps) but repeats
  one desync at frame 300 that the resync fixes; not offered until that is
  understood.
- **DS on the A30 and Mini family** is untested.
- **PlayStation loads before the next release were not exact**: PCSX-ReARMed
  rounded the timers on load, reset the interpreter's part-cycle, the SPU's
  dead-voice/loop/keyon flags and CD-capture clear count, a GPU register
  and the CD FIFO size. `cores/patches/rollback/pcsx-rearmed-001` fixes them
  in Netplay's PCSX build (spruce's 32-bit PCSX keeps them). The recompiler
  also rounds cycles per compiled block, and a load changes where blocks
  start (Spider-Man, Tony Hawk drift a cycle); rollback sessions between
  builds with `NPF_PCSX_EXACT_CLOCK` run `psxclock=auto-exact` (50%, which
  rounds the same everywhere), except the 14 games the core's database
  times itself, which keep their clock and can still drift. Verified on a
  spruce Brick, 13 games. PS is not offered rollback yet (state size and
  save time), so no session reaches this (2026-12-14).
- **Gambatte Dual takes part of a corrupted state** (found 2026-12-09 on Android,
  then the same on a Brick). With Super Mario Bros. Deluxe, `dualstate` offered a
  state whose second half was corrupted: the core refused it, but the pair's state
  and game memory changed anyway. Rollback relies on a failed load changing nothing.
  A short state and a corrupted header are refused cleanly. Every hash in the run
  matches between the two builds.
- **Android hosting `mariodx.test`** (2026-12-09): stops at `mariodx-vs-select` in
  all three runs with an RG Rotate hosting and a Brick joining, with the VS GAME
  press seeming to need a second press; with the Brick hosting it passes. Driven by
  hand from the same menu, the race plays and `check.sh` passes (236 paired
  checkpoints). The cause is not known: the test's fixed waits or something about
  console A on Android.
- **Gambatte Dual's state round trip** (found 2026-12-04 by
  `cores/tests/dualstate.c` on a Brick): a load followed by a save already
  differs (byte 417 of Tetris's state), and 90 frames replayed from a loaded
  state end with different game memory than the run that saved it - though
  two replays agree with each other. Rollback sessions on two Bricks showed
  no desyncs; whether the difference reaches a session is not known yet. Its
  load is atomic (both consoles restored on a failure), but a game that
  fails to load in the second console leaves the first loaded.
- **TGB Dual** loads any state of the right size without checking it, and
  replays differ outside the game's memory. It is ranked below Gambatte.

## Tests

- **`shim/test/romscan.sh` fails by directory order** (4 checks, on v1.3.1 and
  main alike, 2026-12-15): its fake digest gives every periodic fixture ROM the
  same value, so a decoy read first passes as the match. A better digest fixes
  three; "inflates exactly one candidate" also counts the bare decoy's read.
- **`shim/test/session-link.sh` is flaky** ("guests already in the session
  sync again as players arrive"): seen on main and fw/expansion with identical
  sources, 2026-12-15.

## muOS and Android (unreleased)

Gaps and bugs found 2026-12-15 are in
[analysis/fw-parity.md](analysis/fw-parity.md), by number. The ones that make a
session wrong rather than incomplete:

- **An Android host's app restart strands its guests** (A3).
- **Cheats reach the core during a session** (A15, every firmware).
- **A release install stops any hostapd and udhcpd, not only its own** (H3,
  every firmware; fixed for Netplay-Beta): never host, end or turn release
  Netplay off on a device serving DevBridge's network.
- **A leave or end takes 30 s to show in the other player's game** (H4, every
  firmware).
- **`make app-muos` fails for tg5040** (M2).

## Platforms

- tg5050 and my355 build but have never run on hardware.
- H700 is about a dozen devices; only the RG35XXH has been tested.
