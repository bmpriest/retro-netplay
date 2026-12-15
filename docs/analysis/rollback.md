# Rollback

Shared-screen play is lockstep with input delay: a frame waits for the other
player's input, so the delay has to cover the link's worst moment (3 frames ad
hoc, 5 or more through an access point, 11 on a bad day) and every spike past
it is still a stall. Rollback runs the frame on a guess instead and corrects
itself when the guess was wrong. This is the evaluation of how to get it, what
was built on `feat/rollback`, and what the devices and cores allow.

Status: implemented in the shim, off by default (`rollback=1` in the session;
Settings > Rollback on the host, or `netplay.elf --ctl set rollback 1`), covered by
`shim/test/rollback.sh`, and run between two Bricks over house WiFi and over
TURN on the A30 and Mini Flip. Not yet tried through the full UI path.

The host decides it at arm time, in the core exchange, as it decides engines:
each build with `NPF_ROLLBACK` says so in its `netplay_features=` with its
manifest, and the host sends back `rollback_chosen=` (its own setting, and only
for a guest that sent the flag); both write `rollback=` into the session. A
v1.1.0 shim refuses a peer whose session identity carries rollback's offer
bits, so a session with an older device on either side is lockstep, never
refused. The guest's own setting does not count. A session that does no
exchange (a RetroArch peer) is lockstep. `testing/test-rollback-agree.sh`.

## The options

| | What it is | Fit |
|---|---|---|
| **GGPO** (MIT, C++) | The reference library: the game supplies save, load and advance callbacks; GGPO owns the network session, predicts by repeating the last input, replays from the first wrong frame, and tells the faster peer to wait | The method is right; the library is not. It brings its own UDP protocol and handshake where the shim already has `netlink.c`, and has nothing for what a libretro session needs around the frames: sending a state, a late or returning peer, a resync after a desync, a peer's menu. It assumes save and load are exact, which the cores are not (below). It is C++ in a shim that links only libc, and upstream has been still since 2019 |
| **RetroArch's netplay** (GPLv3) | Rollback as RetroArch does it: a state per frame, replay from the last frame every input is known for, input latency that can rise with replay depth, CRCs with a state request on mismatch | Netplay already speaks its protocol as a lockstep peer (`raproto.c`), which is what interop needs: its rollback is local to each RetroArch. Its code cannot be linked into an MIT shim. Its design has no budget for what a replay costs - a slow device stutters and catches up - and no answer to an inexact load: measured here earlier, picodrive mismatched at every CRC with about 50 rollbacks a minute, and fceumm's MMC1 games mismatch until the host's first replay |
| **GekkoNet and other GGPO-likes** | Newer libraries with the same contract | The same mismatch as GGPO: a second transport and session beside ours, exact save and load assumed |
| **Lockstep with a smarter delay** | Keep lockstep, adapt the delay to the link during play | Cheap, but the delay still has to cover the spikes; it only moves the stalls around |
| **Rollback in the shim** (chosen) | GGPO's method written against what is already here: `netlink.c` carries the inputs, the resync barrier carries states, and the shim already owns `retro_run`, input, video and audio | About 500 lines in `shim.c`, no new dependency, no wire format change beyond three bits in the identity. It can be shaped to the two things neither library handles: replay cost on an A53, and loads that are not exact |

Taken from GGPO: save before every frame, predict by repeating the peer's
last input, replay from the first frame that ran on a wrong guess, measure
which device runs ahead and hold it. Taken from RetroArch: compare state only
on frames whose inputs are all confirmed, and reuse the frame's own saved
state for it so a check costs no extra serialize.

## What a core has to do

Two devices guess wrong at different moments, so they load at different
moments. A device that loaded a state and replayed must end up exactly where
one that never loaded does. `shim/test/rbprobe.c` measures that on the
device: the same frames and inputs down four paths - save every frame, with
and without rollbacks, and the same again loading every frame it saves -
comparing both the saved states and the game's own memory.

Spruce Brick (A53 at 1416 MHz, spruce 4.6.0's 64-bit cores), 1800 frames, a
rollback of 1-8 frames every 9:

| core | game | state | frame | save | load | replays as is | loading every frame |
|---|---|---|---|---|---|---|---|
| fceumm | River City Ransom, Mega Man 2 | 14 KB | 2.1 ms | 0.02 | 0.08 | identical | identical |
| fceumm | Super Mario Bros. 3 | 14 KB | 2.0 | 0.02 | 0.08 | game memory identical, state differs | same |
| Supafaust | Contra III, Star Fox | 267-300 KB | 4.0-5.4 | 0.35 | 0.43 | identical | identical |
| Supafaust | Super Mario Kart | 269 KB | 4.1 | 0.35 | 0.42 | state differs (2 bytes) | state differs |
| snes9x | Super Mario Kart | 825 KB | 6.0 | 1.06 | 3.07 | identical | identical |
| picodrive (spruce's) | Streets of Rage 2, Gunstar Heroes | 679 KB | 1.9-2.2 | 0.14 | 0.18 | **diverges** | identical |
| Genesis Plus GX | Streets of Rage 2 | 1.0 MB | 3.3 | 0.18 | 0.72 | **diverges** | identical |
| gpSP | Mario Kart Super Circuit | 426 KB | 1.7 | 0.56 | 0.82 | game memory identical, state differs | same |
| armGBA | Mario Kart Super Circuit | 789 KB | 2.4 | 0.78 | 1.72 | identical | identical |
| mGBA | Mario Kart Super Circuit | 463 KB | 6.8 | 1.59 | 1.79 | game memory identical, state differs | same |
| Gambatte | Tetris | 27 KB | 0.8 | 0.02 | 0.07 | **diverges** | game memory identical |
| Gearsystem | Sonic Chaos (GG) | 226 KB | 4.2 | 1.35 | 1.25 | game memory identical, state differs | same |
| Beetle PCE Fast | GreenSpace | 81 KB | 1.3 | 0.07 | 1.37 | identical | identical |
| Nestopia | River City Ransom | 5 KB | 4.4 | 0.10 | 0.08 | **diverges** | **diverges** |
| PCSX ReARMed (NextUI Brick) | Crash Team Racing | 4.4 MB | 2.4 (menus) | 4.4 | 7.5 | not offered: the save alone | - |

Times are milliseconds, means. The pak's own picodrive build (2.01-b0be121,
`NO_ARM_ASM`) does worse than spruce's: on the NextUI Brick it diverges both
ways, loading every frame only delaying it (first at frame 780 of 3000 with a
rollback every 9 frames).

Three things follow.

**It varies by game and by build, not only by core.** fceumm replays River
City Ransom and Mega Man 2 to identical states; Super Mario Bros. 3 ends with
nine different bytes. Supafaust is exact for Contra III and Star Fox and not
for Super Mario Kart. Two builds of picodrive disagree about whether it can
be done at all. A list of approved cores would be wrong in both directions.

**Most of the difference is not the game.** The nine bytes in Super Mario
Bros. 3 are fceumm's sound output path - the `FAC1`/`FAC2` filter
accumulators, `WAVE` and the DMC's `RWDA` - which a load does not put back
(the same residue [upstream.md](../upstream.md) describes). The game's memory
is identical at every check. So under rollback the shim compares system RAM
and save RAM where the core exposes them, as it already does for Genesis Plus
GX and Gearsystem, and saved states only where it does not.

**An inexact load can still be a pure one.** picodrive's load changes state
beyond what was saved, but always to the same thing for the same bytes. If
every frame loads the state it just saved, every frame starts from a loaded
state on both devices whether or not either rolled back, and they agree:
picodrive and Genesis Plus GX pass that way ("canon" below) at the price of
one load a frame, 0.2 ms for picodrive.

What is left cannot be known in advance, so it is caught in play
([Leaving rollback](#leaving-rollback)): Supafaust exposes no memory to
compare, so its states are compared whole and Super Mario Kart's two bytes
count against it (a real bug, fixed in the [rollback
cores](#rollback-cores)); the pak's picodrive build drifts even in canon when
rollbacks are dense.

Telling the core that a replayed frame will not be shown
(`GET_AUDIO_VIDEO_ENABLE`) was measured and dropped: of the cores tried only
snes9x got faster (4.8 to 3.1 ms a frame), and it then computed a different
game.

## Rollback cores

The table above is what the cores do as shipped. `make rollback-cores` builds
the same pinned revisions with `cores/patches/rollback/` applied, into
`dist/rollback-cores/aarch64/`: cores whose save and load round-trip
exactly, for the best case. They are not shipped and nothing selects them
yet; they are kept apart from the compatibility set because a fix that adds a
field to a state changes its size, and the compatibility cores have to stay
what spruce's RetroArch runs.

### Supafaust

**The DSP-1 and DSP-2 chips did not save a timestamp**
(`supafaust-001-dsp-timestamp-state.patch`). `last_master_timestamp` is what
the chip measures elapsed time from on each access. Nothing rebases it at the
end of a frame (`AdjustTS` is empty for these two chips, unlike CX4's), so it
carries from frame to frame, and it was not in the state. A load kept the
value the discarded frames had left; the chip then ran a different number of
cycles on its next access and `run_count_mod` - the two bytes that differed -
was off from then on. The chip does the game's Mode 7 arithmetic, so this is
the game, not residue. The patch saves the variable: four more bytes in the
state of a DSP-1 or DSP-2 cartridge, no change for any other, and no change
to what any frame computes. It helps lockstep too: a resync's load becomes
exact for these games.

**Replayed frames are not drawn** (`supafaust-002-skip-undisplayed-frames.patch`).
The core already had the question (`GET_AUDIO_VIDEO_ENABLE`) commented out;
the patch asks it, and the shim answers "video off" during a replay for this
core only. Supafaust draws on a second thread from a copy of the PPU's
registers, so emulation cannot depend on it. The emulation thread saves about
10% (3.4 to 3.1 ms a frame in Super Mario Kart on the RG35XXH); the larger
effect is the drawing thread's core left idle.

Patched build, spruce RG35XXH, 1800 frames with a rollback every 9 and
replays undrawn - every state identical at every check:

| chip | games |
|---|---|
| DSP-1 | Super Mario Kart, Pilotwings |
| SA-1 | Kirby Super Star, Super Mario RPG |
| CX4 | Mega Man X2 |
| SuperFX | Star Fox, Yoshi's Island |
| S-DD1 | Star Ocean |
| none | Super Mario World, Super Metroid, Donkey Kong Country, A Link to the Past, F-Zero, Chrono Trigger, Mortal Kombat II, Contra III |

The stock build on Super Mario Kart, 3000 frames: different at 45 of 50
checks. Supafaust's memory is deliberately still not exposed to the shim:
with whole states now exact, comparing them is the stronger check.

Cost is what limits SNES now, not correctness: 3.3-4.7 ms a frame for most
cartridges leaves a window of 2 or 3, and the SA-1 games (7-8 ms) leave 0 or 1.

Not yet run between two devices: the bare harness aborts this core on the
two-CPU spruce Brick (its thread affinity defaults name a CPU that is
offline there), and the other devices were off the network.

## What a device can afford

A replay of N frames costs N frames of emulation, inside the one frame the
frontend gave us. On the spruce Brick a frame of fceumm or picodrive is about
2.1 ms and a save 0.02-0.15 ms, so five or six replayed frames fit beside the
shown one; Supafaust at 4-5.4 ms leaves room for two; snes9x at 6 ms plus a
1 ms save for one. PlayStation does not fit at all: its state is 4.4 MB, a
save 4.4 ms and a load 7.5 ms on the NextUI Brick, before any frame is run.

So the window - how many frames this device will run ahead of the peer's
confirmed input - is not a setting. Each device computes its own every frame
from running averages of what a frame, a replayed frame, a save and a load
cost it (the frontend's time inside its video and audio callbacks excluded):
as many replays as fit, with the shown frame, in 80% of a frame's time, up to
6. A window of 0 is lockstep. The two devices' windows need not match.

fceumm's own sound quality setting moves its frame cost more than anything
else measured: 2.4 ms at Low, 5.2 at High (NextUI's FC.pak default), 7.5 at
Very High. A session with rollback runs Low (decided 2026-11-18; see
[core-options.md](core-options.md)).

A state is saved only before a frame run on a guess (the peer's input for it
not in yet), and before each checkpoint frame: a rollback goes back to the
first wrong guess, so a frame run on the peer's real input is never loaded
again. With an input delay that covers the link, most frames save nothing.
Canon cores still save (and load) before every frame, since both devices
have to load at the same frames. `rollback_save_all=1` restores a save
before every frame, for comparison (2026-12-14).

A device offers rollback only if one save takes under 6 ms (2.5 ms for a
canon core) and the state is under 8 MB, measured once at the handshake.

## How it works

Session line `rollback=1` on both devices; `rollback_delay` (default 1 ad
hoc, 2 through an access point), `rollback_window`, `rollback_budget` and
`rollback_canon` tune it. All of it is in `shim.c` above `retro_run`.

1. **Agreeing.** Each device puts its offer in the identity's mode word (bit
   8: offered; bit 9: canon; bits 16-23: its delay). Rollback is on only if
   both offer it with the same discipline; both adopt the higher delay.
   Otherwise the session is lockstep at the delay lockstep negotiated, which
   is still exchanged as before. A build from before rollback sees a mode it
   does not know and refuses the peer, so the app must only write
   `rollback=1` when both devices have it (today: a setting the player turns
   on on both).
2. **Each frame.** Send our input for frame + delay. Look at what arrived: if
   a frame that already ran used a guess that differs from the peer's real
   input, load the state saved before it and run forward again to the present
   with video and audio withheld. Then, if the frames still unconfirmed are
   within the window, save, run the current frame on the real input or the
   guess, and show it. If not, hold the last picture exactly as lockstep
   does, with the same waiting notice and timeouts.
3. **Checking.** Every 300 frames, once everything before that frame is
   confirmed, the hash taken when its state was last saved is compared with
   the peer's. Nothing extra is serialized and both hash the same thing
   whatever either guessed.
4. **Pacing.** The device that runs ahead does all the guessing. Each side
   measures how far its newest input is ahead of the newest it has received
   - its lead plus the transit time - and sends that with every input (the
   top byte of the input word, above the sixteen buttons). Half the
   difference between its own figure and the peer's, averaged over a second,
   is its lead with the transit time gone; a full frame of it is given back
   by holding frames. Only one device can be ahead, so only one holds.
5. **Everything else is lockstep's.** The first state, a reconnecting peer, a
   host reset, the peer's menu and a desync all go through the existing
   resync barrier, which replaces both timelines; rollback restarts on the
   new one.

## Leaving rollback

Rollback ends at a resync barrier, so both devices switch on the same frame,
when:

- the guest finds a second mismatch on a confirmed frame (one happens in
  lockstep too; two says this game's loads are not exact);
- a device has had no room to replay, or has spent 15% of its frames waiting,
  for two pacing reports in a row;
- a save, a load or a replay fails.

The guest flags its resync request; the host starts one unasked. Both
continue in lockstep at the delay lockstep had negotiated.

**A leave for pacing is for now** (2026-11-28). Waiting on the peer or having
no time to replay is often a passing spell - a burst on the Wi-Fi, a heavy
scene - so the host starts rollback again: no sooner than 30 s after the
first leave, doubling with each one to 5 minutes, and then only at a pacing
report that says rollback would have kept up (`rb_consider_reentry`).

Lockstep's own stall share cannot say that. It runs at the higher delay, and
on house Wi-Fi stalls 6-17% of every report at delay 5 where rollback at 2
stalls 4-7%; a first rule (re-enter under 5% lockstep stalls) never let a
Brick pair back in, and a second (under 15%) passed nearly every report. So
lockstep measures what rollback needs instead: how late each frame's input
from the peer came, against the frame it is for. One that arrived m frames
early was `input_delay - m` frames in transit; one lockstep waited w frames
for, `input_delay + w`. Rollback at delay d with window W holds for each
frame past d + W, so those excess frames over the report's frames are the
share rollback would have stalled; it starts again when that is under half
its leave threshold (7%, 12% on the internet), so a link that only just
passes is not one it leaves again at once. This is the host's side of the
link; a lockstep wait also stops the peer and makes its next inputs later
still, so the estimate errs high. The log gives both numbers: "it would have
stalled N%, lockstep M%, latest input K frames".

No time to replay is the device's cost, not the link's, and lockstep cannot
measure it. The guest marks such a request (`RB_RESYNC_CPU`); the host counts
both devices' and makes the second one final.

It starts a resync of its own kind (`NETLINK_RECOVERY_SYNC_ROLLBACK`,
carrying the delay: the agreed one, or more if an internet link has grown
since); both sides turn rollback on at that barrier, as at the start. The
player sees "Rollback off for now." and then "Rollback on again." A mismatch
or a failed save is a leave for good ("Rollback off for this game."): the
guest marks its request final (`RB_RESYNC_FINAL`) and the host passes that
on in the leave. A reconnect keeps a session that left for now able to start
again; one that left for good no longer offers. Both builds must offer
re-entry (`RB_MODE_REENTER` in the session identity); with an older peer
every leave is for good, as before. Paired consoles (Gambatte Dual) leave by
a delay switch, not a resync, and do not come back yet.
`NETPLAY_ROLLBACK_REENTER_MS` sets the first wait (0: never). On the Bricks
over house Wi-Fi, a forced leave came back 36 s later and stayed in sync.
`shim/test/rollback.sh`: "reenter", "reenter-slow" (a link rollback cannot
cover stays in lockstep), "reenter-cpu" (the second such leave is final).

A failed save, load or replay stops the device at once (`rb_break`): it runs
no further frame and holds the picture ("Resynchronizing...") until the
resync replaces its timeline, or fails the session after the usual wait. A
replay that stopped partway leaves the core at an earlier frame than the
timeline's, so running on would build on a timeline nothing could repair;
until 2026-11-21 it asked to leave and ran the frame anyway. The host's own
state is sent as it stands - a consistent game, perhaps a few frames short.
Paired consoles have no state to resync from and leave only by running to
an agreed frame, so they take the paired recovery instead.
`shim/test/rollback.sh` fails one save on each side (`FAKE_SAVE_FAILS_AT`).

## Measured

### Host, shaped loopback (`shim/test/rollback.sh`)

40 ms +/- 10 ms each way with 1% loss, the fake core with inputs changing
every frame (every guess wrong), 1500 frontend frames:

| | delay | frames run | frames stalled | rollbacks | checks in sync |
|---|---|---|---|---|---|
| lockstep | 8 | 1408 | 93 | - | 12 |
| lockstep | 2 | 849 | 1219 | - | 6 |
| rollback | 2 | 1395 | 116 | 985 | 12 |

Rollback at delay 2 plays as smoothly as lockstep at delay 8, six frames
(100 ms) sooner. The same script covers a one-sided offer, a core whose load
is not exact (two mismatches, then lockstep holds), the same core in canon
(no mismatch), and a state too large to offer.

### Two Bricks over house WiFi (`testing/rollback/pair.sh`)

Spruce Brick hosting (its radio in power save, as it boots), NextUI Brick
joining; the device build of the shim, the pak's compatibility cores, and
`shim/test/harness.c` in place of the frontend, so no screen or audio
output; 2400 frontend frames at about 55 fps.

| core, game | mode | delay | fps | frames stalled | rollbacks (host / guest) | frames replayed, deepest | checks in sync |
|---|---|---|---|---|---|---|---|
| fceumm, River City Ransom | lockstep | 5 | 58.2 | 3.0% | - | - | all |
| | rollback | 2 | 59.1 | 1.1% | 45 / 58 | 182, 4 | all |
| | rollback | 1 | 59.7 | 0.3% | 90 / 23 | 166, 3 | all |
| | lockstep | 5 | 59.4 | 1.1% | - | - | all |
| | rollback | 2 | 58.9 | 1.6% | 41 / 38 | 135, 4 | all |
| | rollback | 1 | 58.7 | 1.9% | 120 / 92 | 360, 4 | all |
| | lockstep, pinned | 2 | 53.1 | 11.6% | - | - | all |
| picodrive, Streets of Rage 2 (canon) | rollback | 2 | 59.1 | 1.3% | 95 / 65 | 279, 4 | all (5400 frames) |

The six fceumm runs are in the order taken, minutes apart on a link whose
round trip moved between 6 and 25 ms median with spikes past 100 ms; 3000
reported frames each. Read down, rollback at delay 1 or 2 stalls about as
often as lockstep at the delay 5 lockstep needs here, and lockstep at
rollback's delay loses a frame in nine. The windows the devices gave
themselves were 3 (the spruce Brick, at 1416 MHz with a 3.2 ms frame) and 4;
the worst rollback frame took 14.5 ms of work.

**A save that arms the core (fixed 2026-11-19).** picodrive's save also
re-arms its 68000 idle-loop detector (`SekInitIdleDet`) to start patching
360 frames after the save, counted on the frame counter the state carries.
That start is not saved and a load leaves it alone. The resync that leaves
rollback has each device save at its own frame (the host what it sends, the
guest the basis for a delta), so after loading the same state the two
detectors began patching idle loops at different frames and the 68000s
parted: Streets of Rage 2 between the RG35XXH and the Mini Flip desynced at
every check after leaving rollback. The state dumps at the first bad check
differed in picodrive's open-bus counter (`Pico.m.rotate`), the Z80 and FM
timing a check earlier, then in 68000 registers and RAM. Lockstep's checks
save on both at the same frames (every 300, under 360) and canon rollback
saves every frame, which is why neither drifted on its own. Both devices now
save once more, discarding the bytes, as they commit any resync
(`equalise_after_resync` in `shim/shim.c`): one serialize per resync. Before:
a desync on the first of three forced leaves on the devices; after: six of
six clean. `rollback.sh` "save-arms" models it (`FAKE_SAVE_ARMS_AFTER`).

An earlier picodrive run of 2400 frames mismatched once (frame 900), resynced
and carried on in rollback; one more would have ended it. That is the pak
build's drift from the table above, at the rollback rate of a real link
rather than the probe's.

Supafaust was not run this way: the core aborts under the bare harness, in
lockstep too.

### PlayStation, two spruce Bricks over ad hoc (2026-12-14)

Crash Team Racing, headless (harness + shim) on both Bricks, Netplay's PCSX
with `cores/patches/rollback/pcsx-rearmed-00[1-3]` (exact loads, psxclock
auto-exact, the compact same-instance layout), delay 2, 3600 frames a run.
In a session a save costs 3.8-4.4 ms, a load 4.7-5.7 ms and a frame
1.4-3 ms (the bare probe: 3.65 and 3.9-4.4 ms).

| Run | Saves | Outcome |
|---|---|---|
| sparse, old window | host 37% of frames, guest 3% | window 2 at the 150% stretch, 0 at 80%; left for lockstep after 32 s |
| save before every frame, old window | 100% | the same, left after 32 s |
| sparse, window charging N-1 saves (x2) | host 20-45%, guest 4-5% | one run stayed in rollback all 60 s (window 2-3, 108 rollbacks, deepest 3, 11 late frames); the other dropped to 80% after 7 late frames, window 1 then 0, left after 33 s |

No desyncs in any run; lockstep at the end of each runs at 60 fps. The device
ahead (the host here) does nearly all the guessing and the rollbacks. A
rollback of depth 2-3 takes 26-50 ms (a load, the replays and their saves),
two or three frames, so PlayStation holds rollback only while the stretch
lasts. What is left to win is the load (about 5 ms) and the save (about 4):
saving every Kth frame no longer helps, since frames run on real input no
longer save at all.

### PlayStation in app sessions, two spruce Bricks (2026-12-14)

Armed through the app, RetroArch, `ctr.test`'s menus and an 8-minute race
with both devices driving. Two devices with the same installed PCSX keep it
in lockstep; when the host chooses rollback and both builds know the exact
clock (`NPF_PCSX_EXACT_CLOCK`), both run Netplay's PCSX instead
(`compat_core.pcsx_rearmed=1`, then `pcsx_exact_clock=1`), and the shim offers
PlayStation rollback only on that build. A stock PCSX saves in about 5.9 ms,
under the 6 ms gate, but its loads are not exact.

- **Ad hoc:** rollback at delay 1 for 72% of the session, 127 rollbacks, no
  desyncs, 59.5 fps, 1.0% stalled. It left for lockstep (delay 3) after 6.5
  minutes for no time to replay, started again 41 s later, and left again
  34 s after that; a second leave for the device's cost is final.
- **House Wi-Fi, lockstep (rollback off for the run):** the handshake's
  90th percentile (30 ms) kept the floor of 5; in play the delay followed the
  router's 95th percentile (80-180 ms) six times, 5 -> 12 -> 7 -> 12 -> 6 ->
  9 -> 7, at 3.9% stalled.

## Paired consoles (Gambatte Dual)

A paired core runs both consoles and the cable between them on each device,
fed both players' inputs, so the pair rolls back as a shared screen does:
predict the peer's input, replay both consoles when it differs, compare game
memory. `rbprobe --dual` (2026-11-19), Tetris walked into a versus game with
the cable busy (up to 1701 exchanges a report): replays are not exact as is,
and identical in RAM and state when every frame loads ("canon"), with the same
final hash on x86, armv7 (Mini Flip, RG35XXH) and aarch64. A paired frame
costs the Mini Flip 2.0 ms at 1.3 GHz, a save 0.17 and a load 0.3 ms: a window
of about 4, where its SNES has none. The RG35XXH at 1.512 GHz (performance
governor): 1.26 ms aarch64, 1.43 ms armv7, save 0.05, load 0.12-0.15 ms - a
window of 6. (Probes from a spruce shell run under its locked conservative
governor unless it is set by hand; the first RG35XXH figures, 4.1-4.6 ms, were
taken that way and were three times too slow.) The frame barrier leaves the cable idle at
every frame boundary, so the pair can be saved every frame as it is.

Gambatte's turbo A and B (X and Y) count in a counter the state leaves out, and
a replay across a turbo press diverges (Mario Deluxe), so paired rollback
strips them from the inputs. Inputs carry the lead count in bits 16-23, as bit
31 is the paired console reset, which a replay applies again. Checks compare
both consoles' system and cartridge RAM, and keep doing so after rollback.

Leaving needs no state: the host names a frame 120 ahead in a delay switch
flagged `DUAL_SWITCH_LEAVE` (a guest asks by the flagged resync request), each
device stops there once every input before it is confirmed - both then hold
the same consoles - and lockstep goes on at the session's lockstep delay, the
frames the rise leaves without inputs neutral on both. mGBA Dual is not offered
(one mGBA console already costs 6.8 ms on the Brick).

armGBA Together (1.8.1, Mario Kart Super Circuit, 2026-11-19) runs both GBAs in
one core through the shared-screen path, and stays excluded. Correct with canon
loading (full state identical at every check, final a3422c4b on x86, armv7 and
aarch64), but the core exposes only console 1's game RAM (EWRAM), so checks
would have to compare the 1.73 MB state, and on the RG35XXH a save is 1.7 ms
and a load 3.7 ms (6.6 ms on its 32-bit build) beside a 4 ms paired frame:
canon alone takes most of the frame, a window of 0. Worth revisiting if armGBA
loads without discarding its recompiled code, or exposes console 2's RAM.
By version, on the RG35XXH at 1.512 GHz (performance governor; 64-bit, 32-bit
loads take 6.5-6.6 ms in all three):

| armGBA | plain replays (full state) | save | load |
|---|---|---|---|
| 1.4 (spruce 4.6.0's) | identical: load exact, no canon needed | 1.70 ms | 3.51 ms |
| 1.6 (v1.6, de50d04) | differ at 3 of 50 checks | 1.68 ms | 3.59 ms |
| 1.8.1 | differ at 6 of 50 checks | 1.71 ms | 3.66 ms |

A frame of both GBAs is 3.8 ms (4.2-4.4 on armv7) at that clock: the ramping
governor barely changed armGBA's figures, whose cost is copying the state.
Threaded video does not apply: armGBA forces it off in Together mode ("linked
consoles run in turns"), and telling it a replayed frame won't be shown
(GET_AUDIO_VIDEO_ENABLE without video) only drops its LCD effects - it still
draws, so replays cost the same. Measured on 1.4 and 1.6: no change in any of
the four setups (1 or 2 video threads, video-off hint, both).

Even 1.4's exact load leaves a window of 0: one 3.5 ms load per rollback
beside a 4 ms frame and a 1.7 ms save every frame. Link-cable cores (Gambatte link, gpSP, armGBA Separate) cannot
roll back: the other console exists only on the other device.

`dual.sh` "paired rollback" runs both cases over a shaped link.

## Open

- **The frontend's share of a frame is not in these numbers.** The pair runs
  have no video scaling or audio output. The window budget excludes the time
  spent in the frontend's callbacks but 80% may still be too generous on a
  device whose frontend is slow; it needs a played session per platform.
- **No way back in for paired consoles.** Shared screen starts rollback
  again after a leave for pacing (above); Gambatte Dual's leave is a delay
  switch at an agreed frame, and coming back would need the reverse switch.
- **The delay is set once.** `rb_delay_from_link` takes the median round
  trip at the handshake and never changes it. It could follow the link the
  way lockstep's delay does (p90, at an agreed frame), or follow observed
  input lateness and replay depth.
- **Equal memory is not equal state.** The checks compare game RAM, which
  avoids false mismatches from sound buffers and pointers, but CPU
  registers, mapper state, timers or video state can differ while RAM agrees
  and show up later. A per-core digest of the deterministic state, or a
  narrow exclusion of known presentation fields, would close it.
- **A menu row on Onion.** NextUI's and spruce's Settings have "Rollback"
  after Hybrid Network Traffic (the host's setting decides); Onion's app is
  on `cfw/onion`.
- **32-bit devices.** The A30 and Minis run these cores slower; the window
  will often be 0 or 1 there. Nothing breaks - the window is per device - but
  whether delay 2 with a window of 1 beats lockstep at 5 on those needs
  measuring.
- **Paired and link modes**: Gambatte Dual rolls back (see above); link-cable
  cores (one console per device) cannot, and armGBA Together is too costly.
- **Rollback cores are not selected by anything.** They are built and
  probed; a session still runs the installed or compatibility core. Using
  them means a third set the devices can agree on at arm time.
- **Next cores.** PCSX ReARMed (a smaller, cheaper state would help lockstep
  resyncs as much as rollback) and picodrive (locate what its load does not
  restore).
- **Upstream.** Supafaust's DSP timestamp belongs upstream as it stands.
  Saving fceumm's sound output path would make its states comparable again;
  picodrive's load being exact would remove its per-frame load.

## Levers for less latency (2026-11-19)

The delay a player feels is the sum of four parts; each has its own levers,
roughly in the order worth trying.

1. **The device itself.** Display buffering, audio buffering and frame pacing
   add lag before the network does, offline too. Not measured end to end yet;
   if it is 3-4 frames, one frame cut there is worth one cut from the network.
   Run-ahead belongs here: it competes with rollback for the same spare CPU,
   so it only fits when rollback is off (a fast LAN).
2. **Saving less often (shim only).** Rollback on the Mini Flip and for
   PlayStation is limited by saving every frame. Saving every Kth frame cuts
   that cost by K and replays up to K-1 more frames per rollback. Where a save
   costs about a frame, that could open a window of 1-2 where there is none.
   No core changes; the first thing to prototype.
3. **The "fast savestates" hint.** GET_AUDIO_VIDEO_ENABLE bit 2 lets a core
   leave out what a rollback does not need. rbprobe knows the flag; which of
   our cores honour it is unmeasured.
4. **The network path.**
   - Internet: how often the rendezvous gets a direct path instead of the
     relay (Tailscale managed one over cellular), and choosing the relay
     region nearest both players rather than a fixed one.
   - Loss and jitter: carrying the last few frames' inputs in every packet
     makes a lost packet free and shrinks the jitter margin (check what the
     shim sends today first).
   - Local: Wi-Fi power save off (done; must survive reboots), ad hoc and the
     USB cable skip the router - making them easy to choose may matter more
     than tuning the router path.
5. **Uneven delay.** The host at delay 0 and the guest taking the whole delay,
   as an option for matches between unequal devices or players.
6. **Delta save states.** Checks already hash game memory, so comparing is
   not the cost; copying is (PCSX's 4.4 MB at 1-2 GB/s is 3-4 ms at any
   clock). A delta made by comparing against the last state reads the same
   megabytes and saves nothing. What would help is knowing what was written:
   either the shim marks the core's RAM buffers read-only and notes the first
   write to each page each frame (no core changes; cost scales with pages
   touched - measure first), or the core keeps dirty pages or an undo log of
   old values, which means tracking every write path including the
   recompilers in PCSX and armGBA. The most powerful lever and the most
   expensive to build and maintain; last, once 1-3 show it is still needed.
