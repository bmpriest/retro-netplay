# Upcoming

What is planned, in rough priority order. Known bugs and limits are in
[known-issues.md](known-issues.md). What exists today is in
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
checks the tag matches `pak.json` and the binaries' build stamp, then opens a spruceOS
pull request with `App/Netplay` from the Spruce zip, as Cheevos does.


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
- NAT testing beyond one carrier and one house network: symmetric NAT and
  CGNAT, for example in a Linux NAT namespace rig.
- Keeping the session when the network changes: a re-pair through
  `Inet_connect` drops the game today, where it could resync as a reconnect
  does.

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

Strudel has that panel (players, End or Leave). Still wanted from the shim on
every firmware: hear a leave or an end over the session link and say so at
once, instead of 30 s of "Waiting for other player" (fw-parity H4).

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
- *(backlog)* Fault injection on hardware: process crash on each side, AP loss,
  supplicant or DHCP failure, partial state transfer, dropped ACK/COMMIT, a
  silent or extra client, mismatched mode/delay/ROM/core, app relaunch with an
  AP live. The matrix covers the happy paths.

## Platforms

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
