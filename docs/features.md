# Features

What Netplay.pak does today, as a player would describe it, and how far each
part has been proven. How to use it is in the [README](../README.md); how it
works is in [implementation.md](implementation.md); what is planned is in
[upcoming.md](upcoming.md); what is known not to work is in
[known-issues.md](known-issues.md); which systems and cores take part is in
[game-systems.md](game-systems.md).

Status words:

- **Stable**: shipped and exercised on hardware, including in the unattended
  [test matrix](testing/test-matrix.md).
- **Experimental**: shipped and working on hardware, with narrow game coverage
  or a known weakness.
- **Untested**: should work, never run on hardware.

## Ways to play

### Shared screen (Stable)

Both devices run the same game, and both see one console: inputs are exchanged
every frame and both emulators advance in lockstep. Systems: NES, SNES, Genesis
and its relatives, Master System, Game Gear, PlayStation, and Nintendo 64 on
64-bit spruce devices (ParaLLEl N64, analog sticks synced; Mario Kart 64's
two-player race at 56 fps on two Bricks). Up to four players: a game seats as
many as its console's adapter allows (Super Multitap, PlayStation multitap,
Team Player and EA 4 Way Play per game), and the other devices watch.

- The two devices need the same ROM content (file names may differ) and a core
  that computes identically on both. When the installed cores differ, both load
  Netplay's matching compatibility core instead.
- The host's save is the game's save. The guest plays on a copy and never
  writes it.
- A desync is detected (state hashes every five seconds) and repaired by the
  host sending its exact state; only the blocks that differ cross the network.
- Either device can quit and relaunch the game; it rejoins the running session.
- Host reset resets both. A guest reset is refused.

Measured: 59-60 fps on NES, SNES and PlayStation, over ad hoc and house WiFi;
Super Bomberman 2 with four players (two Bricks, a Mini Flip and an RG35XXH) at
58-59 fps.

A system with no core every device can run (PlayStation between a 32-bit and a
64-bit device: the two PCSX builds compute differently) shows **Offline** under
the session's cores, and its games start without Netplay rather than desync.

### Link cable (Stable)

Each device runs its own game, and the core's emulated link cable or wireless
adapter is carried over the network. Two players, GBA up to four.

- **Game Boy / Game Boy Color** (Gambatte): Game Link. Linked games may differ:
  Red with Blue, Seasons with Ages.
- **Game Boy Advance** (gpSP Plus, Netplay's build of Ninoh-FOX's): every
  player's GBA on each device over the cable link, or the Wireless Adapter for
  the games that use one. The cable is the default: it also links two
  different games (Emerald with Ruby), which the adapter cannot when only one
  of them has it. The host can switch to the adapter in View Cores; then a
  device whose game uses the adapter, partnered with one that does not,
  reopens its game once on the cable (from v1.3.2, between v1.3.2 devices). Its armv7
  and AArch64 builds play each other. Plain
  gpSP (the Wireless Adapter, Pokémon generation III, Advance Wars 1 and 2) is
  left for a peer from before gpSP Plus.
- **Neo Geo Pocket / Color** (RACE Dual, Netplay's build): both consoles on
  each device, the buttons over the network; SNK vs. Capcom's link fight.
  Not between a 32-bit and a 64-bit device: their builds drift apart.
- **Gamate** (superwhizkid, Netplay's build): the link cable for the devices
  that cannot run both Gamates (below).
- **armGBA** (spruce's GBA core): Netplay picks its Link Mode for the
  session, Together where both devices can run it (the A30 and up), Separate
  on the Mini family. **Separate** links one console per device over the
  cable or Wireless Adapter: the full serial link, not just gpSP's titles.
  **Together** runs every console on both devices with shared inputs; each
  device shows and plays its own. spruce now ships it as **arqGBA**, its new
  name (`arq_gba_libretro.so`, options `arq_gba_*`). Netplay runs arqGBA
  exactly as armGBA, translating the option names in the shim, but as its own
  engine (`arqgba-together`, `arqgba-separate`): an arqGBA and an armGBA build
  are different cores (on devices, armGBA crashed loading arqGBA's state), so a
  session runs arqGBA only where every device has it, and mGBA Dual or gpSP
  Plus otherwise.

Each device keeps its own save. Reset affects only the local console.

### Instanced link (Experimental)

Each device emulates *both* consoles and the cable between them, and only
controller inputs cross the network, so the cable never waits on WiFi. Netplay
uses it whenever both devices can (see [engine-matrix.md](engine-matrix.md)).

- **Gambatte**: Game Boy and Game Boy Color, any link game. A Pokémon trade
  between Silver and Crystal ran 13,500 frames without a desync.
- **mGBA**: every GBA link mode, including games gpSP cannot link, such as
  Mario Kart: Super Circuit. 64-bit devices only. On NextUI it needs Netplay's
  MGBA.pak (Configuration > Cores > Extras); without it, GBA falls back to gpSP
  and a game gpSP cannot link names the device that should install mGBA.
- **Gearsystem**: Game Gear Gear-to-Gear, on every device (Netplay's own
  3.9.25 build). Each device shows its own Game Gear; OutRun's VERSUS HUMAN
  races at 60 fps over ad hoc.
- **WonderSwan Dual** (Beetle WonderSwan, handheld-link-cores' dual build):
  WonderSwan and WonderSwan Color, every device, across word sizes (a Brick
  and a Mini Flip held step at ~57 fps).
- **superwhizkid Dual**: Gamate, 64-bit devices, with rollback; World Cup
  Soccer's two-player match at 60 fps on two Bricks.

Both devices need both games, because no ROM crosses the network. If either
device lacks one, the game restarts on the ordinary link path.

### Nintendo DS local wireless (Experimental)

Each device runs its own DS, and the DS radio crosses the network, so games
with DS local wireless see each other as if in the same room. Download Play is
not covered.

- **DSperate** (DSP.pak, which Netplay installs): see
  [nintendo-ds/dsperate.md](nintendo-ds/dsperate.md).
- **DraStic** (NDS.pak from the Pak Store, with Netplay's radio added): see
  [nintendo-ds/drastic.md](nintendo-ds/drastic.md).
- Any pairing works, DSperate and DraStic included, as they share melonDS's
  LAN protocol.

Mario Kart DS races at 54-58 fps over ad hoc and around 30 fps through a house
access point; three consoles (two Bricks and a Mini Flip, DraStic) race at
46-51 fps. Asphalt: Urban GT 2 also races. DS wants ad hoc. Each DraStic
console gets its own wireless MAC, which three-console groups need.

On spruce, Configuration > Cores > NDS picks the emulator sessions run when
both are installed; until a player picks one, spruce's own choice decides.

## Connecting

### Ways to connect

- **House WiFi**: both devices on the same network.
- **Ad hoc** (Stable on Brick-class hosts): the host creates its own
  `netplay-XXXX` network and the guest joins it. Network quality and performance depend on the radio and topology;
  a nearby ad hoc host is not necessarily faster than a house access point. Hosts that can run an access point
  alongside their station keep their house connection, held to the ad hoc
  network's channel for the session so a roam cannot pull the network away;
  **Ad Hoc Network Switch** instead leaves it, for a quieter channel (on
  spruce the station is kept connected-but-idle, so spruce's own Wi-Fi
  handling after each game does not bring it back). Devices without an
  AP-capable radio cannot host ad hoc (the option is hidden), but can join.

- **USB-C cable** (Experimental): **Host over USB cable** / **Join over USB
  cable** link two Bricks directly, no radio involved; the Bricks pick which
  end is the USB host from the ports used. An RG35XX H can only be the host
  end, and its menus say which way round to plug the cable. Cable sessions
  use at least one frame of input delay. See [cable.md](cable.md).

### Finding a host

Join lists hosts heard on the house network and `netplay-` networks found by a
WiFi scan, merged into one list. A host that has already moved to its own
network is still found.

### Getting the guest's WiFi back (Stable)

A guest that joins an ad hoc network gets its usual WiFi back when the session
ends, when the host disappears (a watchdog notices within about a minute), when
the app next opens, or from Configuration > Debug > Restore Wi-Fi.

### WiFi power save (Stable)

**Disable Wi-Fi Power Saving** keeps the radio awake while a session is armed,
which matters most for DS. On H700 devices the driver must be reloaded to
change it, which drops WiFi briefly and lasts until reboot.

## Sessions

### Three and four players (Experimental)

Up to three guests join one host over house Wi-Fi or ad hoc; internet rooms
stay two-player. Every player is listed on each device, P1 the host. A device
that joins during a game, or whose game seats fewer players, spectates if it
has the same game and core open; a different game is refused. A spectator
never pauses the players, and a guest that leaves frees its place. So does a
guest whose device has been out of reach for a minute: the others' next games
are set up for the players still there. If it comes back, it takes its seat
again and is counted in.

### A session outlives the app

Hosting or joining *arms* a session; games launched from NextUI's own menus
then play over Netplay until the session ends. The app can be closed: a small
background service keeps a host discoverable and reports who is connected. The
app's main screen shows the session while one is armed, and X ends it. A reboot
ends it.

### When the other player goes away

- A player in their emulator's menu pauses the other device, without a time
  limit, with "Waiting for other player (menu open)...". After 30 seconds the
  waiting player may also choose to stop waiting.
- A player whose device crashes, sleeps or loses the network leaves the other
  with **Wait / Continue solo / Exit game**. Continue solo keeps playing alone;
  the session stays armed for later games. With three or four players, a guest
  gone for a minute is dropped from the session, as if it had left.

### Saves and save states

Frontend save states, auto-save and auto-resume are off during a session: a
save state from one device means nothing to the other. Rewind is off with them,
and fast forward is held to the game's own speed. In-game saves work as
described per mode above.

spruce and Onion keep a save folder per core. When a session runs another
core than the one the player launched (gpSP Plus for gpSP, Gambatte Dual for
Gambatte), the session reads and writes the save in the launched core's folder,
so progress is the player's own either way (v1.3.2). NextUI keeps one save
folder per system and needs nothing.

### Game invitations

NextUI sends invitations from its MinArch wrapper and receives them through
Varnish with A ACCEPT / B DECLINE, even when the START quick menu is disabled.
A matching ROM must exist at the offered relative path; offers during gameplay
are ignored.

On Spruce, starting a game during a session offers it to the other device, whichever of
the two starts it. If that device is in spruce's game menu, its menu pauses and
Netplay asks over it, with the game's box art (QOI or PNG, from the system's
`Imgs` folder):

- **A Play** starts the same game there, through spruce's own launcher.
- **B Not now** puts the menu back exactly as it was.
- **X Browse <system>** (Browse GB, Browse Genesis) reopens spruce's menu on that game in its system's list,
  or on the nearest game this device has (Pokémon Red beside an invited Blue),
  for picking a different one. This takes several seconds: spruce restarts its
  menu to get there.

A device that is in a game, or in an app's own menu, does not see the
invitation. The prompt is up in about 0.7 s on an RG35XXH and 1.4 s on a Brick.

### Core options

Core options that change the game (region, clocks, fceumm's sound quality and
the like) run the host's values on both devices for the whole session, and
every session uses the built-in BIOS, boot ROM and so on rather than files one
device may not have. Changes made in either emulator's menu wait until the
session ends. See [analysis/core-options.md](analysis/core-options.md).

## Cores

- **Session cores** (Experimental): Netplay picks one core per system for each
  session from what every device has, by device tier (64-bit, A30, Mini
  family), and loads it in place of the firmware's choice. Players don't pick
  cores. On NextUI a system counts only with an emulator pak for it installed
  (its ROM folder); Cores says where to get a missing one. The full table is [engine-matrix.md](engine-matrix.md); peers on
  builds before v1.0.0 keep each device's own core.
- **Engine pins** (testing only, decided 2026-11-18): `ctl engine SYS ENGINE`
  on the host runs that engine for a system in the sessions it arms,
  whatever the table ranks first, tier and word size included, as long as
  both devices have it and the table lists it for that system (armGBA is
  listed for GB and GBC below Gambatte for this). `ctl engine` lists the
  pins, `ctl engine SYS auto` and `ctl engine clear` remove them; the host's
  broker.log says when a pin was used or why not. No menu shows them: the
  table stays what players get. `testing/internet/campaign.sh` pins mGBA
  Dual for GBA and armGBA Together for GB/GBC in those phases.
- **Compatibility cores** (Stable): when two devices' installed cores would
  compute differently, both load the same packaged build for that session, and
  the game shows "Starting with compatibility core..." for two seconds. When no
  common build exists the game starts anyway with "Core builds differ. Desyncs
  may occur...".
- **Installs Netplay manages**: MGBA.pak, DSP.pak and the DraStic radio, from
  Configuration > Cores > Extras. Each backs up what it replaces and can put it
  back.
- **Temporary launch hooks.** Netplay wraps NextUI's emulator paks with
  bind mounts that vanish on reboot; Configuration > Turn Off Netplay removes
  them; hosting or joining installs them again. Managed pak installs and backups
  are separate persistent changes.

## NextUI integration

The quick menu and icon need Varnish.pak to draw over NextUI; Netplay offers to
install it (see [analysis/varnish.md](analysis/varnish.md)). Not on the A30.

- **Quick menu** (Experimental): START, or buttons you choose, opens a small
  Netplay menu over NextUI's menus to host or end a session without opening
  the app.
- **Netplay icon** (Experimental): an N at the bottom of NextUI's screens, dim
  with no session, half lit while hosting, fully lit once connected.
- **Game Switcher shortcut** (Experimental): while armed, the Game Switcher
  holds only Netplay, so it is one press away; history comes back when the
  session ends.

## Diagnostics

- **Verbose debugging logs** (off by default): a complete log per game launch,
  kept per game and session under NextUI's `logs/netplay-games/`, so a crash
  survives NextUI truncating its own log on the next launch.
- **Run checks**: bindings, paths, cores and networking, with what failed.

## Platforms

| Platform | Devices | Status |
|---|---|---|
| tg5040 | TrimUI Brick, Brick Hammer, Smart Pro | Stable; the main test device |
| h700 | Anbernic RG XX family on BaseOS (about a dozen devices) | Stable on the RG35XXH, the one tested; other models differ in ports, radios and controls |
| my282 | Miyoo A30 | Shared screen and link; no ad hoc hosting, no instanced mGBA, no Varnish |
| tg5050 | TrimUI Smart Pro S | Untested |
| my355 | Miyoo Flip | Untested |

Spruce has a native PyUI front end, a combined core list and session-aware
RetroArch/DS wrappers, on the devices above plus the Miyoo Mini family and
spruce's dArkMoss devices. Its device coverage and validation limits are in
[analysis/spruce-parity.md](analysis/spruce-parity.md). NextUI-only features are
the quick menu, status icon and GameSwitcher shortcut.

Onion / RedOnion (Experimental) has a Miyoo-UI front end for the Miyoo Mini
Plus and Mini Flip, with ad hoc hosting and joining, internet rooms and the
3-4 player session screen; its sessions run Netplay's armv7 compatibility
cores.

Hybrid Network Traffic defaults on for LinkPlay (UDP inputs/hashes, reliable
TCP state/control/link traffic and input retransmission). Off selects TCP-only
inputs/hashes for the next session. RetroArch protocol is unchanged and does
not carry NETPACKET link modes. Session save backups default on (three retained).
See [release.md](release.md) for the Complete archive contents and build commands.
