# shim/parts

`shim.c` is still one compilation unit: it `#include`s these files in the
order below, so every file can use what an earlier one declares (the shim's
statics stay file-local and the built `.so` is the same as before the split).
The makefile compiles only `shim.c`; do not add these to `SOURCES`.

This is step 1 of the refactor (code moved, nothing changed). Each file is
named for what most of it holds; some still carry neighbours from the old
order, noted below. Later steps move those, add the per-core profile table,
and give each area its own header so they compile separately.

| Order | File | Holds |
|---|---|---|
| (head) | `../shim.c` | includes, the wrapped `Core`, session-wide state, logging, input-stall counters |
| 1 | `session.c` | CPU pinning, notices, option overrides, built-in firmware, stale session files, session id and mode |
| 1b | `roster.c` | who is in the session: player count, this device's slot, the identity and checkpoint barriers (which slots have answered), mechanisms' player limits |
| 2 | `profiles.c` | which core this is: `CORE_PROFILES`, one row per core (link path, the console each player slot shows, options forced alike, player count), and armGBA's link mode |
| 3 | `agree.c` | what both sides settle before play: instanced-core contract, required options, input delay from RTT (also `rb_read_session`, `find_option_override`) |
| 4 | `core.c` | loading the real core, the netpacket bridge, the environment callback |
| 5 | `paired_core.c` | paired core options and the shadow (two-copy) pair |
| 6 | `state.c` | core identity, save memory, capture/apply/scrub state, checkpoints, priming |
| 7 | `lockstep.c` | shared screen: options exchange, handshake, recovery and failure UI, pause, delay switches, pacing, checks/divergence (also link pacing) |
| 8 | `link.c` | driving the core's netpacket callbacks |
| 9 | `frontend.c` | video/audio/input wrappers, paused-frame overlay, `retro_set_*`, init/deinit, controllers, reset |
| 10 | `paired.c` | paired (instanced) link: bootstrap, ROM rebuild, frames, agreement, delay switch |
| 11 | `retroarch.c` | sessions with a RetroArch peer |
| 12 | `rollback.c` | rollback |
| (tail) | `../shim.c` | `retro_run`, serialize, cheats, content hashing, load/unload, memory |

Mechanisms and player counts (the multi-peer work): shared screen 2-4,
rollback 2, RetroArch peer 2, link as many as the core supports, paired 2.
