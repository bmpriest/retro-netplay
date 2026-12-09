# Upcoming

What is planned or open, in rough priority order. What exists today is in
[features.md](features.md). Items carried over from the old implementation plan
are marked *(backlog)*; check the code before starting one, as some have been
partly done along the way.

## Next

### One pak

Releases ship one pak per firmware with its compatibility cores bundled
(`NextUI-Netplay-Complete.zip`, also the Pak Store download, and
`Spruce-Netplay-Complete.zip`). Decided 2026-12-04: no smaller "Core" edition
and no in-app core downloader. See [release.md](release.md).

### Release automation

For 1.1.0: a workflow that, on a published (non-pre-release) GitHub release,
checks the tag matches `pak.json` and `SOURCE_COMMIT`, then opens a spruceOS
pull request with `App/Netplay` from the Spruce zip, as Cheevos does.

### Open for after v1.3.0

- **Mini Flip off the network after a session**: the Flip drops off every
  network when a session ends or the host's ad hoc network restarts.
- **NextUI DS invitations**: DSP.pak and NDS.pak start their emulators
  without MinArch, so a DS game on NextUI sends no invitation, and a spruce
  host's DS invitation finds no `Roms/NDS` on NextUI. Set aside 2026-12-04.
- **armN64 1.5 on Vulkan**: faster than ParaLLEl N64 (55-58 fps) but repeats
  one desync at frame 300 that the resync fixes; not offered until that is
  understood.
- **Invitations without Varnish on NextUI** and **Vulkan on TrimUI**: set
  aside 2026-12-04.
- **Internet rooms past two players.**
- **DS on the A30 and Mini family** is untested.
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

### USB-C cable

Shipped in v1.1.0 for Bricks, with H700 as the USB host only
([cable.md](cable.md)). Open: other devices as the gadget end.

### Internet play and the session link: tests outstanding

Built and tested on the house Wi-Fi only (two Bricks, a Brick and the spruce
H700). Not yet tried:

- A real internet session from outside the house (only relay or
  outside-network runs count as internet tests).
- A relayed session since TURN answers are checked for MESSAGE-INTEGRITY
  (2026-11-28); TURN itself ran on the A30 and the Mini Flip (`ea211fc`).
  The Worker's per-host logins (`METERED_SECRET`) were tried and taken out:
  Metered takes about 3 minutes to issue a new login, longer than a host
  waits, so those sessions found no relay. The shared `METERED_KEY` login
  stays; direct paths should carry most sessions, and TURN can be turned off
  at the Worker if its traffic grows.
- The session link over ad hoc and the USB cable.
- A v1.1.0 peer: invitations and the session end falling back to the old
  datagrams.
- An invitation sent from spruce, and the inviter's "accepted - waiting for
  them..." screen (the guest connected before it could show).
- spruce's internet Host and Join on devices other than the H700, and at
  screen sizes other than 640x480.

Not yet done:

- A security review of the PAKE: it is a CPace variant with its own hash and
  encoding, checked against no test vectors, and its session identifier holds
  only the room number (no purpose or unique session ID).
- Two ways a third party who knows a host's or guest's address can spoil a
  pairing, found by fuzzing the pipe (2026-11-28). Neither lets anyone in:
  a forged CONFIRM to a host that has just answered a guest ends that
  attempt, and a forged REPLY that reaches a joining guest makes it give up
  with "passkey refused". The handshake could be bound to the address its
  HELLO came from, and a guest could wait out its timeout for a REPLY that
  verifies before calling the passkey wrong.
- NAT testing beyond one carrier and one house network: symmetric NAT and
  CGNAT, for example in a Linux NAT namespace rig.
- Keeping the session when the network changes: a re-pair through
  `Inet_connect` drops the game today, where it could resync as a reconnect
  does.

Known limits, left as they are: an internet host serves one connection at a
time, so a second arming while a guest's link is up gets "no room"; the LAN
link listener takes a link from any device on the network; a guest on a very
lossy link can lock a room in about two joins (decided: such a link would not
play well anyway).

### Onboarding and RetroArch

First-run onboarding is implemented (`launcher/common/pak_onboarding.json`), including the
optional Wi-Fi power-saving choice and save-backup guidance. RetroArch protocol
selection and Spruce integration are implemented. Broader external-firmware
coverage remains future work; NETPACKET link modes use LinkPlay.

## Play features

### Open-game invitation: what is left

Invitations are implemented on both Spruce and NextUI ([features.md](features.md#game-invitations)).
Still open:

- **Matching by content, not file name.** The offer names the ROM by its path
  under `Roms/`, so a differently named copy of the same game reads as "not on
  this device". A persistent local ROM index keyed by system and content hash,
  consistent with the runtime identity check across raw ROMs, ZIPs, CUE/BIN and
  M3U, would let the receiver find its own copy.
- **Replies.** The sender only learns that the offer arrived, not whether it
  was accepted, declined or the game is missing.
- **Browse speed.** Opening spruce's menu on the game takes about 6 s, nearly
  all of it spruce's loop and PyUI starting again; PyUI has no command to jump
  to a game while it runs.

### Guest mode (simple client)

A joining device that stays in Netplay.pak while the host chooses the game,
then launches its own matching copy on an invitation. The setting exists,
hidden, and nothing reads it. Earlier designs had the host send the ROM and
core; that has copyright, storage, authentication and code-execution problems
and is not planned. If it is ever revisited, the save rule is settled: in
shared screen the host's save is sent; in link play the guest keeps its own,
because a Pokémon trade needs two trainers.

### Controller ports and more players

1. **Swappable controller ports**: a negotiated emulated port per device,
   independent of host/guest, changed at a frame barrier on both devices.
   Small, and the prerequisite for the rest.
2. Three and four players shipped in v1.3.0 (shared screen with the
   consoles' adapters, GBA links, spectators; see [features.md](features.md)).
   Left: **drop-in seats**, a player replaced mid-game rather than spectating
   until the next one, with an explicit policy for the empty seat.

### In-game status and controls

The shim's overlays only exist while the core runs; MinArch stops calling it
while its own menu is open. A panel beside that menu (session status, end
session, rejoin) needs a narrow MinArch hook. Do not read `/dev/input` behind
the frontend's back from inside a game.

### PlayStation memory card 2

Card 2 is disabled during sessions so the guest cannot persist anything. A
guest-owned local card 2 for in-game exchange is possible, once it is decided
whether it persists, whether it ever reaches the host, and how a resync treats
a game that cached card state.

## Robustness

- *(backlog)* Bind a session to its peer: authenticated pairing, admission tied
  to the gameplay sockets, no queued socket taking over after a disconnect.
- *(backlog)* A bounded wait for a fresh supplicant scan instead of whatever was
  cached. (Discovery records already expire: a host silent for 6 s leaves the
  Join list, 2026-11-15.)
- *(backlog)* After the app restarts, decide from observable hostapd, radio and
  session state, never from cached UI flags; never regenerate an SSID or drop an
  AP that serves a live peer.
- *(backlog)* Failed arm checks return to the Host or Join flow they came from;
  recovery text says which side is sending and which receiving.
- Done 2026-11-15: checkpoint writes run on a worker thread (a PCSX checkpoint
  cost the emulation thread 26 ms every ~5 s on a Brick; MD 4 ms), and each
  game start clears other sessions' host checkpoints and dead guests' save
  directories from /tmp; a guest removes its own on exit.
- The state hash needs a volatile-field exclusion list before it can be trusted
  for RTC cartridges (Gambatte writes the host clock into state at power-on).
- `CORE MISMATCH` folds in `library_version`, so builds differing only in flags
  are reported. Reported, never enforced.
- *(backlog)* Fault injection on hardware: process crash on each side, AP loss,
  supplicant or DHCP failure, partial state transfer, dropped ACK/COMMIT, a
  silent or extra client, mismatched mode/delay/ROM/core, app relaunch with an
  AP live. The matrix covers the happy paths.

## Systems and cores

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

## Platforms

- tg5050 and my355 build but have never run on hardware.
- H700 is about a dozen devices; only the RG35XXH has been tested.
- **muOS: Pickles' own netplay (`PKNP/4`) as a session option.** Revisit
  once the muOS port works otherwise (hosting, ad hoc joining, front end,
  packaging). The cheap form is Netplay *driving* Pickles on muOS ↔ muOS
  sessions: discovery, invitation and session from Netplay; the shadow starts
  Pickles with `--netplay-host`/`--netplay-join=<peer>` instead of the shim.
  This needs two checks first:
  - whether a start-up join still stops for the on-screen pairing code;
  - how Pickles' 300-frame state-digest check treats cores whose state is
    not stable between devices (Gambatte, Genesis Plus GX).

  A full reimplementation, to let NextUI, spruce and Onion devices join stock
  muOS, is not worth it as things stand:
  - **TLS 1.3** with mutual ephemeral certificates and a derived pairing code.
  - **Byte-identical core files.** The handshake compares the core file's
    SHA-256, so a peer needs muOS's own build, and muOS 2606's picodrive,
    snes9x, gambatte and pcsx_rearmed need glibc 2.38 (the Brick has 2.33).
  - **An undocumented, fast-moving protocol**, in GPL-3 source.

  It becomes worth it only if MustardOS publishes a stable spec. Details are
  in the 2026-12-08 assessment (Pickles source `retro/netplay/`, muOS
  frontend `1c149630`).

## Upstreaming

[upstream.md](upstream.md) has every fix that belongs in another project, with
the evidence and a proposed patch for each: the fceumm and picodrive state
round trips, RetroArch's RESUME bug, spruce's WiFi import and in-game menu.
Each of these would shrink what Netplay has to ship:

1. `HAVE_NETWORK=1` for Gambatte in NextUI's cores makefile: one line, and no
   separate Gambatte link core.
2. Gambatte's serial receive timeout.
3. gpSP's two RFU fixes (the original author's work, still unmerged).
4. `SET_NETPACKET_INTERFACE` in MinArch: about ten lines, and any netpacket core
   could link without the shim.
5. DSperate's emulator fixes (VCOUNT writes, late transport `begin()`, LAN join
   retry) to DSperate, and the launcher and pad changes to josegonzalez's pak.
   DSP.pak could then be an overlay like DraStic's instead of a full fork.
6. Varnish's ICON and MENU commands, input grab and H700 port, from the
   bmpriest fork to Helaas's repository ([analysis/varnish.md](analysis/varnish.md)).
