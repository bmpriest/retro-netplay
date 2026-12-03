# Systems and cores

Every emulator pak in NextUI's Base and Extras bundles, and what Netplay.pak can
do with each. Pak and core names come from the NextUI tree
(`skeleton/BASE`, `skeleton/EXTRAS`, `makefile`), not from memory.

## How to read this

**Multiplayer?** - whether the original hardware supported two or more players on
one console and one screen. That is what shared-screen netplay reproduces: a
single emulator instance, both devices in lockstep, inputs exchanged per frame.
A handheld says "no" here because there is nothing on one console to share.

**Link Cable?** - two separate facts, because they are routinely conflated:

- `no` - the hardware had no link capability at all.
- `hardware only` - a real cable or adapter existed, but **the core does not
  emulate it**. Nothing the pak can do reaches these; the gap is upstream.
- `yes` - the core emulates the serial hardware, so the shim can carry its
  traffic via `SET_NETPACKET_INTERFACE`.
- `partial` - the core emulates *some* of the hardware's multiplayer, for
  *some* games. GBA is the only entry in this state; see below.

**Implementation** - what this pak actually does:

- `link` - link-cable play. Two instances, each its own screen; the core
  generates the traffic and we transport it.
- `netplay` - shared screen, one instance in lockstep.
- `-` - the shim does not drive this core, so launches are stock.

The mode is chosen by the shim from the core it wraps, not from a menu:
gambatte and gpSP get link, the paired cores (instanced link, chosen by Netplay
for the session; see "Session cores (engines)" below) get instanced, everything
else gets shared screen.
The DS emulators are not libretro cores; see the last table.

## Base

Seven systems, installed by default.

| System | Core | Multiplayer? | Link Cable? | Implementation |
|---|---|---|---|---|
| FC | fceumm | yes (2, or 4 via Four Score) | no | **netplay** - proven (River City Ransom in the test matrix) |
| GB | gambatte | no | **yes** - Game Link emulated | **link** - proven (Tetris); **instanced** with the paired core |
| GBC | gambatte | no | **yes** - Game Link emulated | **link**; **instanced** - a Silver/Crystal trade over 13,500 frames |
| GBA | gpsp | rarely (single-cart multiboot) | **partial** - wireless adapter only, see below | **link** - proven for the supported titles, 213s unbroken (Advance Wars 2) |
| MD | picodrive | yes (2, or 4 via multitap) | hardware only - EXT port not emulated | **netplay** - proven (Streets of Rage 2, Gunstar Heroes) |
| PS | pcsx_rearmed | yes (multitap) | hardware only - SIO1 link not emulated | **netplay**, experimental - Crash Team Racing at 59-60 fps between AArch64 devices; the A30 cannot pair |
| SFC | snes9x (tg5040, tg5050, h700, my355) | yes (multitap) | no | **netplay** - proven (Contra III); packaged Supafaust fallback pairs with my282 |
| SFC | snes9x2005 (my282) | yes (multitap) | no | shared-screen; packaged Supafaust fallback pairs with arm64 |

The SFC split is not a build-flag difference. Four of the five platforms build
Snes9x 1.63; my282 builds Snes9x 2005, a 1.43-era fork - **different
emulators**, which cannot stay in sync directly at any input delay. Compatibility
negotiation resolves the split by loading the same pinned Supafaust revision on
both devices. Supafaust uses an explicitly encoded state stream: ARMv7 and
AArch64 produced the same 277,033-byte state and hashes for Kirby Super Star.

`PS` is the hardest determinism case in the set. pcsx_rearmed is
nondeterministic by default (its recompiler thread races the emulation thread),
so the shim forces `pcsx_rearmed_drc_thread=disabled`; with that, two AArch64
devices stay in sync. Across architectures it is still out of reach: it has
architecture-specific subsystems (`assem_arm.c` vs `assem_arm64.c`, and 33 NEON
files in `gpu_neon`), so pairing with the A30 would need a portable CPU *and*
GPU path on the weakest device for the heaviest system. See
[analysis/determinism.md](analysis/determinism.md).

## Extras

Thirty paks. Seven use a core the shim drives; the rest launch stock.

| System | Core | Multiplayer? | Link Cable? | Implementation |
|---|---|---|---|---|
| 32X | picodrive | yes | no | **netplay** - untested |
| FBN | fbneo | yes (arcade, 2+) | no | Stock only; Netplay does not wrap it |
| FDS | fceumm | yes | no | **netplay** - untested |
| GG | picodrive | no | **yes** in Netplay's Gearsystem (every device); stubbed in picodrive and Genesis Plus GX | **link** - Gear-to-Gear, see below |
| SEGACD | picodrive | yes | no | **netplay** - untested |
| SG1000 | picodrive | yes | no | **netplay** - untested |
| SMS | picodrive | yes | no | **netplay** - untested |
| SUPA | mednafen_supafaust | yes (multitap) | no | **netplay** - untested |
| A2600 | stella2014 | yes | no | - |
| A5200 | a5200 | yes (up to 4) | no | - |
| A7800 | prosystem | yes | no | - |
| C64 | vice_x64 | yes | no | - |
| C128 | vice_x128 | yes | no | - |
| VIC | vice_xvic | yes | no | - |
| PLUS4 | vice_xplus4 | yes | no | - |
| PET | vice_xpet | no | no | - |
| COLECO | gearcoleco | yes | no | - |
| CPC | cap32 | yes | no | - |
| LYNX | handy | no | hardware only - ComLynx not emulated | - |
| MGBA | mgba | rarely | **yes** - full GBA SIO | **instanced link (experimental)** - Mario Kart: Super Circuit races on two Bricks and on a Brick with an RG35XXH |
| SGB | mgba | yes (via SNES multitap) | no | - |
| MSX | bluemsx | yes | no | - |
| NGP | race | no | hardware only - link not emulated | - |
| NGPC | race | no | hardware only - link not emulated | - |
| P8 | fake08 | yes (2) | no | - |
| PCE | mednafen_pce_fast | yes (up to 5 via multitap) | no | - |
| PKM | pokemini | no | hardware only - IR link not emulated | - |
| PRBOOM | prboom | no | no (netgame not in this core) | - |
| PUAE | puae2021 | yes | hardware only - null-modem not emulated | - |
| VB | mednafen_vb | no | no - the link accessory never shipped | - |

## Core builds per platform

Which revision of each core a platform ships is not documented anywhere in the
NextUI tree, so this is read from the build definitions:

| platform | source |
|---|---|
| my282 | local NextUI checkout |
| tg5040, tg5050 | local NextUI checkout |
| h700 | `pvaibhav/NextUI`, branch `h700` |
| my355 | `apommel/NextUI`, branch `my355-latest-rebase` |

**The four arm64 platforms are byte-identical.** `workspace/<platform>/cores/makefile`
for tg5050, h700 and my355 does not differ from tg5040 by a single character -
same 28 cores, same three pins, same flags. Whatever is true of one is true of
all four. my282 is the only platform with its own core set.

| core | my282 | tg5040 | tg5050 | h700 | my355 |
|---|---|---|---|---|---|
| picodrive | `b0be121b` | `b0be121b` | `b0be121b` | `b0be121b` | `b0be121b` |
| pokemini | - | `78656d46` | `78656d46` | `78656d46` | `78656d46` |
| fceumm | `afe65ef1` | floats | floats | floats | floats |
| gpsp | `69e86ebe` | floats | floats | floats | floats |
| pcsx_rearmed | `050981b6` | floats | floats | floats | floats |
| gambatte | floats | floats | floats | floats | floats |
| snes9x | - | floats | floats | floats | floats |
| snes9x2005 | floats | - | - | - | - |
| mednafen_supafaust | - | floats | floats | floats | floats |

### What NextUI 6.15.0 ships

Read from the cores in the 6.15.0 release (2026-10-13) with
`retro_get_system_info`, not from the makefiles - most of these float, so the
release is the only record. tg5040, tg5050 and h700 ship identical revisions
(6.15.0 builds h700 itself; my282 and my355 come from other trees).

| core | 6.15.0 ships | Netplay builds |
|---|---|---|
| mgba | `0.11-1-7a12d6d` | same revision + lockstep drivers (MGBA.pak) and the paired frontend |
| gambatte | `d9d6cd0` | the bmpriest fork `b3803b3`; upstream since its base is two translation commits |
| gpsp | `5819380` | same revision + the RFU patches (`v1.1.0-netplay-5819380`) |
| fceumm | `ac0d00a` | compatibility core `3544ff5` |
| snes9x | `fae2fea` | compatibility fallback is Supafaust `e25f667` |
| mednafen_supafaust | `642d1d1` | compatibility core `e25f667` |
| pcsx_rearmed | `c881679` | compatibility core `febf224` |
| picodrive | `b0be121` | compatibility core `7102a71` (2.04) |

The compatibility cores we do not patch are pinned to the revisions spruce ships
(prebuilt in the spruceOS repo since 2025-05-31; spruce updates them only on
request). They are still the common build both devices fall back to, on ARMv7
and AArch64 alike. On AArch64, Netplay's builds of fceumm, picodrive and
Supafaust at those revisions play and serialize identically to spruce's own
binaries (corecmp, 2026-11-03). gambatte, gpsp and mgba keep Netplay's own
patched builds.

Those pins match spruce's 64-bit RetroArch (`RetroArch/.retroarch/cores64`).
Its 32-bit RetroArch (`ra32.*`, which runs `RetroArch/.retroarch/cores`: the
A30, the Miyoo Mini, and PS and other heavy systems on 64-bit devices set to
raBuild 32-bit) ships different revisions of every one of them - built
2025-10-08 (f033f8ee8) and restored 2026-01-02 (109ebc490). The spruce build
ships a second armv7 set for those, `make compatibility-spruce32`
(`*_REV_SPRUCE32`), as `App/Netplay/cores/compatibility/armv7`:

| core | spruce `cores` (32-bit) | spruce `cores64` | Netplay's spruce32 armv7 build |
|---|---|---|---|
| fceumm | `(SVN) 5cd4a43` | `(SVN) 3544ff5` | `5cd4a43` |
| picodrive | `2.05-975cdaf` | `2.04-7102a71` | `975cdaf` (libretro/picodrive) |
| snes9x | `1.63 5a40cd5` | `1.63 49f48456` | Supafaust, as on aarch64 |
| mednafen_supafaust | `1.29.0 75c658c` | `1.29.0 e25f667` | `75c658c` |
| pcsx_rearmed | `r25 228c14e` | `r25 febf224` | `228c14e` |
| gpsp | `v1.1.0-5819380` | `v1.1.0-5819380` | Netplay's gpsp (my282 build) |
| gambatte | `v0.5.0-netlink 0092232` | `v0.5.0 a85fe7c` | Netplay's gambatte (my282 build) |
| mgba | `0.10-dev ec5ecb26d` (OnionOS's) | `0.11-dev 88b2273` | - |

Under qemu-arm, the spruce32 fceumm, picodrive and Supafaust builds play and
serialize identically to spruce's 32-bit binaries over 3600 frames
(2026-11-04; Bubble Bobble, Squatch Quest, Streets of Rage 2, Gunstar Heroes,
Contra III, Super Mario Kart). Supafaust needed spruce's build, not ours: its
DSP-1 is float HLE, and our classic_armv7_a7 build (-Ofast, NEON-VFPv4 fused
multiply-add) rounded Super Mario Kart's DSP-1 state differently from spruce's
generic VFPv3-D16 one. The spruce32 Supafaust is the plain unix build with
`-ffp-contract=off`. pcsx_rearmed was not compared (no disc image on the host).

Netplay.pak's own armv7 set keeps the shared pins, since negotiation needs the
same compatibility version on both devices. Those builds also matched spruce's
32-bit binaries for Bubble Bobble, Streets of Rage 2 and Contra III, despite the
different revisions, and the shared-pin Supafaust computed the same Super Mario
Kart on armv7 and aarch64 (qemu, 3600 frames).

Which of spruce's own 32-bit and 64-bit core builds can play each other, measured
on device: [analysis/32-vs-64bit.md](analysis/32-vs-64bit.md).

### What "floats" means, and why it matters here

From `workspace/all/cores/makefile`:

```make
cd src && git clone --depth 1 ... $(1)
$(if $($1_HASH), ... git checkout $($1_HASH) ...)
```

With no `_HASH`, the build takes a shallow clone of **HEAD at the moment the
release was built**. The revision is therefore a function of the build date, not
of anything recorded in the repository - so two platforms, or two releases of
the same platform, can ship different code with no visible difference in the
tree. That is precisely how my282 and tg5040 diverged on fceumm.

The my282 pins for fceumm, gpsp and pcsx_rearmed were added by this project to
stop that; the comment in that makefile records why. They are the exception,
not the norm.

### Consequences for shared-screen play

- **picodrive is the only core pinned identically across all five platforms**, so
  MD, SMS, SG1000, 32X, SEGACD and GG are the safest systems for cross-device
  shared screen. That is not luck - it is the one core someone pinned deliberately.
- **pokemini is pinned across the arm64 four** but absent on my282.
- **Everything else floats.** Two devices of the *same* platform, flashed from
  releases built weeks apart, can carry different fceumm or gambatte builds and
  desync with no way to tell from the version string. `CORE MISMATCH` folds
  `library_version` in for this reason.
- **SFC cannot cross the my282 boundary at all**, and no pinning fixes it: it is
  snes9x versus snes9x2005, two different emulators.

Verified on hardware: `gambatte v0.5.0 9b3b5e3` and `picodrive 1.2.3` report
identically on the A30 and the Brick.

## Session cores (engines)

A session picks one core (an *engine*: a core plus how Netplay drives it) per
system, the same on both devices, whatever firmware each runs.

- **The table** (`app/engines.c`) lists the engines best first for each
  system. Each row gives the lowest tier that runs it and whether 32-bit and
  64-bit builds play each other (measured: [analysis/32-vs-64bit.md](analysis/32-vs-64bit.md)).
  Tiers: 1 Miyoo Mini family, 2 A30, 3 64-bit devices.
- **Devices** report which engines they can run, as their firmware finds them.
  spruce reports RetroArch's cores. NextUI reports its system and pak cores plus
  Netplay's packaged ones: its own Supafaust, and mGBA Dual only once MGBA.pak
  is installed (before that it reports mGBA as *installable*).
- **The host decides.** For each system it takes the first engine both
  devices have, within the lower tier, that also works across word sizes
  where it needs to. A 64-bit spruce device paired with a 32-bit one runs
  32-bit cores (`compat_ra32`), so it counts as 32-bit. The host sends its
  decision with its manifest. Each device writes `engine.<SYS>=` and, for its
  own files, `engine_core.<SYS>=` into the session. Launchers on both
  firmwares load that core in place of the one the game was opened with,
  while the shim keeps that core's filename.
- **A peer from before engines** sends no list. Every system then runs each
  device's own core, as before.
- The paired cores follow the decision: `instanced_gambatte` and
  `instanced_mgba` are set from it, as is armGBA's Link Mode (Together,
  Separate when a Mini plays).

| System | Ladder, best first (lowest tier) |
|---|---|
| FC, FDS | FCEUmm |
| SFC | Supafaust, then Snes9x |
| MD, SEGACD, 32X | PicoDrive |
| GG | Gearsystem link (Netplay's build, every device), Gearsystem (the firmware's, for a peer without the link build), PicoDrive |
| MS | PicoDrive |
| GB, GBC | Gambatte Dual, then Gambatte link |
| GBA | armGBA Together (2; past two players 64-bit only, seats 3), mGBA Dual (3), gpSP Plus (every device: the Miyoo Minis, RedOnion and four players), gpSP link (peers from before gpSP Plus) |
| PS | PCSX ReARMed (both devices the same word size) |
| NDS | not in the table: DSperate and DraStic already pair |

**gpSP Plus is the GBA engine every device has**: Netplay ships Ninoh-FOX's
build (`make cores-gpsp-plus`, pinned to its v1.2.1 commit) for every
platform. Its Cable Link runs every player's GBA on each device (2-4) and
sends only buttons; the games that use the Wireless Adapter use that, each
device running its own GBA. The Miyoo Minis and RedOnion always run it (armGBA
is too heavy there), and so does any four-player session until armGBA
Together is tested with four 64-bit devices.

**Plain gpSP is left for a peer from before gpSP Plus, and it links only the games it knows**:
Advance Wars 1 and 2, Pokemon Gen III, and the other Wireless Adapter titles
in gpSP's own list (`shim/gpsp_games.h`, from the pinned gpSP). Only Advance
Wars and Pokemon are tested on devices. When a session falls back to gpSP and
the game is not on the list, the shim shows why instead of playing. If the
host saw that mGBA Dual would have worked, the message says which device
should install mGBA (Netplay > Cores).

**Genesis Plus GX and Gearsystem** cannot be checked by comparing whole
states. Genesis Plus GX writes its Z80 IRQ callback and its YM2612/YM2413
table pointers into every state, and ASLR moves them in each process.
Gearsystem's 32-bit build also differs from run to run. For these two cores
the shim's periodic check hashes system RAM and cartridge RAM instead.

The matrix every known device pair resolves to is generated, not written:
[engine-matrix.md](engine-matrix.md) (`make test` fails if it is stale). Add a
device profile to `testing/engines-test.c` when a device or firmware is added.

## Notes on the awkward cases

**Game Gear links through Gearsystem.** Gearsystem 3.9.20 (2026-09) added
Gear-to-Gear to its libretro core in the same shape as the paired Gambatte:
two Game Gears and the cable between them inside one core, pad 1 playing
console 1 and pad 2 console 2, one state holding both. Netplay ships its own
3.9.25 build (`gearsystem_link_libretro.so`, `make cores-gearsystem`, one
AArch64 binary for every 64-bit device and one armv7 binary, in the my282
override folder, for the 32-bit ones) and runs it as an ordinary
shared-screen lockstep session - both devices run both consoles - in which the
shim switches the link on and has each device show and hear its own console:
the host console 1, the guest console 2. A patch
(`cores/patches/gearsystem-001-linked-console-ram.patch`) exposes console 2's
work RAM so the periodic state check covers both consoles. Engine
`gearsystem-link` heads the GG ladder for every pair, mixed word sizes
included: the armv7, AArch64 and x86-64 builds hashed identically (both
consoles' RAM, the frame and the audio, every 300 frames) over 18,000 frames
of a linked OutRun race under qemu, and a state saved by either ARM build
loads into the other and plays on to the same hashes. A 64-bit spruce device
facing a 32-bit one loads the armv7 build under its 32-bit RetroArch. Only a
peer without the link build (an older Netplay) falls back to plain
Gearsystem, then PicoDrive, where the link port is empty. Genesis Plus GX is
not used for Game Gear. Device-tested on two 64-bit spruce devices (Brick and
RG35XXH) with OutRun's VERSUS HUMAN
(`testing/devbridge/gg-outrun.test`).

picodrive and Genesis Plus GX cannot do this. picodrive's Game Gear I/O area is
a plain 8-byte array (`io_gg[0x08]`, pico/pico_int.h): ports `0x01`-`0x05` -
parallel data, direction, TX, RX, serial control - are storage, written and
read back with nothing between them, and `case 5: d = Pico.ms.io_gg[5] & 0xf8`
masks off the status bits, so a game polling "has a byte arrived?" is told no,
permanently. Genesis Plus GX's `io_gg_read` is the same stub. Under either, a
Game Gear game sees one console with nothing on the cable.

**GBA is narrower than "link cable" suggests.** gpSP does not emulate the GBA
link cable (the serial multi-play port used by most multiplayer GBA games). What
it emulates is the **Wireless Adapter (RFU)**, which was a later accessory that
comparatively few games ever supported - and gpSP's implementation is
effectively special-cased around a short list:

- Advance Wars 1 and 2
- Pokemon Generation III (Ruby/Sapphire/Emerald/FireRed/LeafGreen)

So the GBA row is real and proven, but it covers those titles rather than the
GBA multiplayer library. A game that used the serial cable and never supported
the wireless adapter has nothing for the shim to carry, no matter how well the
transport works. This is the main argument for the mGBA row below.

**armGBA (spruce's default GBA and GB/GBC core) carries its own link
modes.** Its **Separate** mode runs one console per device and speaks the
netpacket interface, so the shim carries its cable (and Wireless Adapter)
traffic exactly as it does gpSP's; its **Together** mode runs every
console (two to four) on every device and expects the frontend to
exchange controller inputs, which is the shim's shared-screen path. The
mode is the core's own `armgba_link_mode` option, and armGBA reads it and
its other link options only when the game opens, so both devices must
open it with the same values. Joining settles that: each device sends
Link Mode, Number of Players, both link ports, Game Boy link timing and
Game Boy model from its own option file, the host's values win (a host
on Off or GameCube takes the guest's Together or Separate, else
Separate), and both session files carry the result
(`armgba_link_mode=`, `option.armgba_*=`). The shim forces those values
into the core before the game loads, and the guest checks Link Mode once
more against the host's when they connect: if they differ (a session
edited after joining) it refuses to play and says so rather than run one
side Together and the other Separate. Changing the option after joining
needs a rejoin (or `ctl.sh sync` on the guest). The shim also answers
the core's netplay client-index query (host 0, guest 1) and runs the
built-in BIOS on both devices. In Together each device shows and plays
only its own console (host player 1, guest player 2): the shim sets
Screen Layout to that player, keeps L2/R2 (which change the layout)
from leaving the device, and turns the controller-switch combo off.
Players should set Number of Players to the number of devices for
netplay. On NextUI the core is not bundled;
a pak that ships `armgba_libretro.so` is routed the same way.
nextui-armgba-pak (armGBA.pak) is one, pinned to the armGBA build spruce
ships so the two report the same version and state size; its ROM folders
(`Game Boy Advance (armGBA)` and so on) name a pak rather than a system,
so the launcher takes the system from the folder's name and a GB or GBC
game there still runs the session's Gambatte engine. A Brick on
armGBA.pak against a spruce RG35XXH played Mario Kart: Super Circuit
Together (2026-11-17): every checkpoint agreed, 57 fps. Both
modes are device-proven on two spruce handhelds: Separate carried a
full Advance Wars 2 turn exchange and Tetris and Super Mario Bros.
Deluxe matches. Together, with each device on its own console, played
two-player Mario Kart (VS race), Tetris and Super Mario Bros. Deluxe
between a spruce RG35XXH and a spruce Brick at 57-58 fps with every
checkpoint agreed. Between a 32-bit A30 and a 64-bit device Together
cannot work for Game Boy games: the two builds' states differ in size
(Tetris 841924 vs 843364 bytes), and the guest refuses at connection.
armGBA's 32-bit build also needs an 8-byte-aligned buffer to save a
state into (it faulted on the A30 otherwise); the shim hands it one. (Tetris DX's own link probe
did not engage in Separate; the same games link in Together.) Exact
GBA link timing floods progress grants, so the shim drains up to 512
packets a frame and never freezes armGBA in its starved-link dialog:
a blocked frame is the cable working, and the core's own timeout
reports a peer that is really gone.

**mGBA emulates GBA link properly, but not over libretro's netpacket
interface.** Checked against the source rather than assumed: `libretro.c` at
revision `925f0f0` (and `7a12d6d4b`, which NextUI 6.15.0 ships) contains no
reference to `SET_NETPACKET_INTERFACE`. An
earlier draft of this file claimed it did; that was wrong.

What it has instead is better suited to the instanced route. mGBA ships a
**lockstep coordinator** - `src/gba/sio/lockstep.c`, with a matching
`core/lockstep.c` - designed to link several GBAs running in one process, which
is what mGBA's own desktop frontend uses for multiplayer. It arbitrates transfer
start, mode changes and hard sync across up to four players behind a mutex.

Two limitations found by inspecting the stock build were:

- The libretro build compiles `src/core/lockstep.o` but **not**
  `src/gba/sio/lockstep.o`, so the GBA SIO driver that would use it is absent
  from the shipped core.
- It is built with `-DDISABLE_THREADING`, which matters because the coordinator
  is written to be driven from multiple threads.

The experimental paired core now takes the second route. Its build adds the GBA
lockstep driver and a separate libretro frontend owning two `mCore`s, a
`GBASIOLockstepCoordinator`, and a cooperative `runLoop` scheduler. It implements
the same dual ABI used by paired Gambatte, so Wi-Fi carries controller inputs and
checkpoints rather than SIO exchanges. Synthetic tests complete hundreds of raw
multiplayer transfers without a lockstep assertion, and two Bricks completed a
Mario Kart: Super Circuit race with audio. This is an experimental
implementation, not a replacement for the stock mGBA core. Beta artifacts build
for tg5040, my282 and h700. Paired hardware play is validated on two Bricks and
on a Brick with an H700 (`testing/devbridge/mkart.test`); my282 cannot sustain
the current same-thread paired core.

**Shared screen requires the same core build on both devices.** Every `netplay`
row above assumes it. `NO_ARM_ASM=1` is necessary and sufficient for picodrive,
established against every available build including Trimui's own. See
[analysis/determinism.md](analysis/determinism.md) and
[analysis/state-sync.md](analysis/state-sync.md).

**"Untested" means untested, not expected-to-fail.** The seven Extras rows with
a supported core should work; none has been run.

## Outside NextUI's bundles

| System | Emulator | Multiplayer? | Link Cable? | Implementation |
|---|---|---|---|---|
| NDS | DSperate (DSP.pak, installed by Netplay) | no | **yes** - DS local wireless emulated, melonDS LAN protocol | **local wireless** - one DS per device; Mario Kart DS and Asphalt: Urban GT 2 race. See [nintendo-ds/dsperate.md](nintendo-ds/dsperate.md) |
| NDS | DraStic (NDS.pak 0.14.1-0.15.1 from the Pak Store, plus Netplay's radio overlay) | no | **yes**, through Netplay's radio hook | **local wireless** - pairs with DSperate too. See [nintendo-ds/drastic.md](nintendo-ds/drastic.md) |
