# muOS port plan

Written 2026-12-08 on branch `cfw/muos`. This was planned from source only: no
device has run any of it yet.

| Checkout | Revision |
|---|---|
| Netplay | `afc5118` (v1.3.1) |
| muOS frontend (`../../muos-frontend`) | `1c149630` |
| muOS internal (`../../muos-internal`, a shallow clone) | `7f54b01` |
| grout (`../../grout`) | `5a8266c` |
| DevBridge (`../DevBridge.pak`) | `d5cb53f` |

Items marked **verify** were read from source and have not been checked on a
device.

## Summary

muOS is the fourth firmware. It uses the same pattern as spruce and Onion:

- a headless `netplay.elf` built with `FIRMWARE=muos`, driven through `ctl`;
- `launcher/muos/` holding `firmware.sh`, an app entry and a hook;
- shadows bind-mounted over the emulator binaries while Netplay is on;
- a front end for the menus.

The hardware is mostly devices Netplay already builds for (H700 Anbernics and
the TrimUI Brick family). The aarch64 shim and cores should therefore carry
over. The new work is on the firmware side:

- **Two libretro runtimes.** muOS runs games in RetroArch *or* in **Pickles**
  (`muxretro`), its own libretro frontend. Each core assignment picks one. The
  shim has never been validated under Pickles.
- **A different launch path.** `launch.sh` reads a 9-line request from
  `/run/muos/content` and runs `/opt/muos/script/launch/{lr,mu,ext}-*.sh`.
  Those scripts call `/usr/bin/retroarch` or
  `muxretro` (`/opt/muos/frontend/muxretro` on 2606.0, `frontend/module/` in the newer source) with `<core.so> <rom>`.
- **A different Wi-Fi owner.** `S02network.sh` owns `wpa_supplicant` and
  `dhcpcd`, and builds the supplicant config at run time from
  `/opt/muos/config/network/*`.
- **No UI toolkit for apps.** muOS's own menus are LVGL on SDL2 and are built
  in-tree. A third-party app has to bring its own UI.

The UI is the open decision (see below). Everything up to a two-device LAN
session can be built and tested with no UI at all, driving `ctl` over SSH
through DevBridge. So the order is: **DevBridge basics → hook and shim on one
runtime → two-device session → front end**.

## Inventory: RG35XXH (2026-12-08)

Read over SSH, with the RG35XXH joined to the Brick's Netplay ad hoc network
and reached through the Brick. The full output is kept outside the repo.
Nothing on the card was changed; the test binaries went to `/tmp/np-inv`.

| Item | Found |
|---|---|
| muOS | `2606.0_ANDROMEDA`, build `db2a3bd0`, `board/name=rg35xx-h` |
| Kernel | 4.9.170 aarch64 |
| Userland | Buildroot glibc 2.44. BusyBox 1.36.1 with `timeout`, `setsid`, `nohup`, `unzip`; also `python3` and `jq`. The old-BusyBox workarounds are not needed |
| Capabilities | `/opt/muos/capability/` is empty, so every capability is on |
| RetroArch | `/usr/bin/retroarch` 1.22.2 (the same version spruce ships). The per-device builds are in `share/emulator/retroarch/retroarch-{rg,tui,rk,vita}` |
| Pickles | `/opt/muos/frontend/muxretro`. This is **not** `frontend/module/muxretro`: the source checkout is newer than this release. Read the path from `mu-general.sh` at hook time rather than hardcoding it |
| RetroArch config | `savestate_auto_load`/`auto_save` = true, `network_cmd_enable` = true on port 55355. Saves in `/run/muos/storage/save/{file,state}`. The session overlay must turn the auto states off |
| Default runtime | **Pickles.** GB, GBC, GBA, MS and MD carry `mu-` assignments. FC and SFC have no `core.cfg`, so the first launch asks |
| ROM folders | `/mnt/mmc/ROMS/<Full Name> (<TAG>)`, e.g. `Nintendo Entertainment System (FC)`. The tag in brackets matches Netplay's tags. There is no `/mnt/union` |
| Cores | 194 in `/opt/muos/share/core`, including fceumm, snes9x, supafaust, picodrive, genesis_plus_gx, gambatte, gpsp, mgba, pcsx_rearmed and gearsystem |
| Wi-Fi | RTL8821CS, nl80211. AP mode is supported, and there is a second interface `wlan1`. `wpa_supplicant -c /etc/wpa_supplicant.conf`, `dhcpcd`, `network/monitor=0` |
| Hosting tools | **No hostapd.** `udhcpd` and `iw` are present. Hosting ad hoc needs a bundled hostapd; joining needs nothing new |
| SSH | muOS's own Dropbear on port 22 (root/root) |
| Hooks | `user_init=0` (user hook scripts off) |
| ABI | The NextUI `tg5040` `netplay_shim.so` resolves all its libraries and `dlopen`s. The NextUI `netplay.elf` doesn't run (`libmsettings`, `libUMP` missing), as expected: muOS needs the headless `FIRMWARE=muos` build |

What this changes:

- **Pickles first.** It is the default runtime here.
- **Guest-only first.** The muOS device joins; a NextUI device hosts.
- **The shim needs no muOS-specific build** to load.

## Progress

**2026-12-08: first muOS session.**
- **Builds:**
  - an `h700` shim (`eb3dc13`) from `build-platforms`;
  - the headless engine, `make app-muos MUOS_PLATFORMS=h700` (`FIRMWARE=muos`: `-DNETPLAY_SPRUCE -DNETPLAY_MUOS`).
- **The app:** `launcher/muos/mux_launch.sh` gives `--ctl` and `--env`. With no front end it only shows a notice.
- **The harness:** `testing/devbridge/device/ctl.sh` finds the muOS install.
- **The run:** an RG35XX H (muOS 2606.0) joined a Brick (NextUI) host by address on the Brick's ad hoc network (`ctl join 10.0.0.1`).
  - The engines agreed (Genesis on PicoDrive, from the packaged compatibility cores on both).
  - The hook came up over RetroArch and Pickles.
  - *Streets of Rage 2* played shared-screen through Pickles on the guest and MinArch on the host. Both were launched by DevBridge.
  - The guest logged 84 in-sync checkpoints and no desyncs, at 59.1–60.0 fps, with a 1% stall at most. The host ran at 59.7–60.0 fps with no stalls.
  - Screenshots from both showed the same frame.
**2026-12-08: muOS hosts.**
- **No code changes were needed.** The H700's no-`hostapd` route served the network on the RG35XX H:
  - a second `wpa_supplicant` (muOS's 2.10, built with AP support) on `wlan1`;
  - muOS's `udhcpd` serving `10.0.0.0/24`.

  `can_host_adhoc=1` was right.
- **The run:** `ctl host adhoc` put `netplay-N62E` up on channel 1 in about a second, and the Brick's `ctl join adhoc` found it and joined (3 ms round trip).
- **Reversed-role game:** *Streets of Rage 2* with muOS hosting. The host ran at 60.0 fps with no stalls, a host checkpoint every 300 frames, and the Brick in sync at each; no desyncs.
- **Follow-ups found:**
  - **Subnet clash.** A host whose station is on *another Netplay network* (also `10.0.0.0/24`, `10.0.0.1` taken) ends up with two interfaces on one subnet and the peer's address as its own. Real use has the station on a home network, but the app should refuse to host there, or drop the station first.
  - **Slow guest end (not a bug).** `ctl end` on the RG35XX H went through the Wi-Fi restore (`wifi not back through spruce's supplicant after 25s`). It was on a `netplay-` network, the Brick's, joined by hand from muOS's menu, so leaving it was right. The 25 s were the restore finding no home network once the Brick's AP had died.
  - **Rig note.** The Brick's `hostapd` died after almost 7 hours up, with `TXRX_WRN` climbing in dmesg (the XR829 degradation CLAUDE.md describes). That dropped the RG35XX H off its network mid-test.
**2026-12-08: the front end on muOS.** We went with option A from the front-end decision above: Netplay's NextUI front end, built for muOS.
- **Build:** `FIRMWARE=muos` is now `main.c` with NextUI's common code and the H700 platform layer, plus `NETPLAY_SPRUCE`/`NETPLAY_MUOS` for the engine. `--ctl` still runs headless.
- **`app/muos/stage-platform.sh`** copies NextUI's platform folder at build time and changes it for muOS, checking each change:
  - **key codes:** `muOS-Keys` codes for Y, L1/R1, L2/R2, SELECT, START, MENU and L3/R3;
  - **stick axes:** muOS's ABS_X/Y and ABS_RX/RY;
  - **no double input:** `muOS-Keys` is not also opened as an SDL joystick;
  - **resource root:** `SDCARD_PATH` is `/tmp/netplay-nextui`.
- **`app/muos/msettings.c`** stubs `libmsettings`, because NextUI's `InitSettings` would apply NextUI's volume, brightness and display calibration over muOS's.
- **`mux_launch.sh`** builds `/tmp/netplay-nextui/.system/res` from the app's `res/nextui` (NextUI's art and fonts at scale 2, from the pinned source), runs muOS's `SETUP_SDL_ENVIRONMENT`, and gives the UI NextUI's name for the board (`np_muos_nextui_device`: `rg35xx-h` is `rg35xxh`), which picks the panel size.
- **The result:** on the RG35XX H it looks and draws like NextUI's (OpenGL ES), reads `muOS-Keys` through evdev, and showed the live session it was in.
- **To check:** every button, and the 720-wide boards (RG34XX, RG CubeXX).

**2026-12-08: muOS joins ad hoc.**
- **`wifi-platform.sh` now knows muOS.** Whatever the hardware, `np_is_muos` selects:
  - `iw` for association;
  - muOS's `dhcpcd`;
  - its supplicant at `/var/run/wpa_supplicant`.
- **The shared-supplicant route.** muOS takes spruce's way, where the firmware's own supplicant stays: `np_shared_supplicant` is used in `adhoc-join.sh` and the watchdog. Leaving reloads muOS's own network file (`wpa_cli reconfigure`), because muOS writes only its one configured network there and Netplay never saves into it.
- **Starting the station** goes through `S02network.sh restart`.
- **Socket lookup.** The station socket lookup skips Netplay's own AP supplicant, which also protects the NextUI H700.
- **The run:** with the RG35XX H's own hotspot stopped and the Brick hosting a fresh `netplay-45VJ` (never saved on the RG35XX H), `ctl join adhoc` on the RG35XX H found it and joined on the first attempt, 14 s later. Its address came from `dhcpcd`, and the watchdog armed with a `spruce` restore record.
- **Host tests:** `testing/test-wifi-platform.sh` covers the muOS profile and leave step.
- **Not checked on a device:** the restore after a session (back to muOS's configured network). In this rig muOS's configured network is the Brick's old one, so there is no home network in reach to come back to.
- **Not done yet:**
  - **The restore on a device**, with muOS configured for a network that is actually there.
  - **Power save on muOS:** it stays at the nl80211 policy. The H700's 8821cs changes it only on a driver reload, which would go through `S02network.sh`.
  - **The subnet clash** above.
  - **The `h700` override cores:** without them, GB and GBC fall back from Gambatte Dual to `gambatte-link`.
  - **Per-game logs:** a guest without `verbose_logs` logs its shim output to whatever launched the game (DevBridge's log here).
  - **Also outstanding:** the `tg5040` engine for muOS, a front end, packaging, and DS.

## How muOS launches content

Source: `muos-internal/script/mux/launch.sh` and `script/launch/*.sh`.

1. muxplore resolves the core. It tries a per-file `<rom>.cfg`, then a per-folder
   `core.cfg`, then the Core Assignment screen. These files live under
   `/opt/muos/share/info/content/<path>`. It writes `/run/muos/content`, nine
   lines: name, core `.so`, system, catalogue, lookup, launch id, mount, dir, file.
2. `frontend.sh` runs `script/mux/launch.sh`. That script picks a runtime from
   the launch id's prefix:
   - `mu-` is Pickles;
   - `ext-` is a standalone emulator;
   - no prefix is RetroArch when `/opt/muos/capability/retroarch` allows it,
     and Pickles otherwise.
3. It picks a launcher in this order:
   - a per-ROM, per-core or per-folder override in
     `/opt/muos/share/info/override/<x>.sh`;
   - otherwise the manifest's `launcher` (default `general.sh`), with the
     runtime's prefix, from `/opt/muos/script/launch/`.
4. The `content_start` hook runs (opt-in, synchronous, 10 s cap). Then:
   - `lr-general.sh`: `retroarch -v -f [$RA_ARGS] -L /opt/muos/share/core/$CORE "$FILE"`
   - `mu-general.sh`: `muxretro /opt/muos/share/core/$CORE "$FILE" [--fresh]`
     (`--fresh` when `/tmp/ra_no_load` exists, i.e. no auto-loaded state)
5. When the game exits, `content_finish` runs, then cleanup, then the frontend
   comes back. Exit code 64 together with `/run/muos/content_switch` means an
   in-game content switch.

Pickles already has netplay of its own, **PKNP/4**:

- TLS 1.3, lockstep, TCP 55435 and UDP 55436 (`muos-frontend/retro/netplay/`);
- started from its pause menu, or with `--netplay-host`/`--netplay-join`;
- per-core policy in `retro/coreinfo/`.

It is not a peer for Netplay's protocol. As with RetroArch's netplay, it must
stay off during a shim session.

## Where to intercept

| Option | Survives | Covers | Verdict |
|---|---|---|---|
| **Bind-mount shadows over `/usr/bin/retroarch` and `muxretro`** (Onion's `ra-hook.sh`) | Until reboot or `ctl off`; writes nothing to the firmware | Every libretro launch in either runtime | **Recommended.** Proven pattern; armed only while Netplay is on |
| Override launchers in `/opt/muos/share/info/override/<core>.sh` | Permanently, on the rootfs, until a muOS update changes it | Per core, all runtimes | Fallback if bind mounts misbehave. It writes to the firmware, and updates or Archive Manager may clobber it |
| `MUOS/hook/content_start` | While the user's hook setting is on | Notice only: a hook can't change what runs | Not useful as the hook. Maybe later for invitations |
| Coredb manifest defining the shim as a core | Only while the user assigns it | Per system, and it replaces the whole system definition | No |

Details for the shadows (all **verify**):

- **Process names.** Suspend quiesces by name (`muxretro`, `retroarch`), and
  `suspend.sh` sends `/usr/bin/retroarch --command`. So the stashed real binaries
  must keep those basenames, as Onion's do, and the shadow must `exec` them.
- **The Pickles shadow** passes `--fresh` on every session launch, and refuses
  `--netplay-*` in a session.
- **The RetroArch shadow** appends Netplay's session config overlay to
  `RA_ARGS`, as on spruce and Onion. Check `CONFIGURE_RETROARCH`'s precedence
  against `/opt/muos/share/info/config/<core>/`.
- **Archive Manager installs.** Installing an update this way replaces the app
  folder while the hooks may be mounted, which is the failure that corrupted a
  NextUI card. So `mux_launch.sh` brings the hooks down before it does anything
  else when its own files changed. The README tells users to turn Netplay off
  before updating. The shadows hand over to the current copy, as Onion's do.

## Component plan

### Engine (`app/`)

- Add `FIRMWARE=muos` to `app/makefile`, building with
  `-DNETPLAY_SPRUCE -DNETPLAY_MUOS` like Onion. That way the 28
  `NETPLAY_SPRUCE` paths (headless engine, RetroArch-family behaviour) apply,
  and muOS differences go in `NETPLAY_MUOS` branches. If the muOS branches pile
  up, rename `NETPLAY_SPRUCE` to something like `NETPLAY_HEADLESS` in a separate
  commit; that is a refactor, not part of the port.
- **`system_core_path`**: `/opt/muos/share/core/<core>_libretro.so`. Netplay's
  link and paired cores ship in the app's `cores/` folder, as on Onion.
- **`NS_runChecks`**: RetroArch and/or `muxretro` present; the hooks up; the
  shim's ABI loads.
- **The systems map**, a `launcher/muos/systems.sh`. It answers which core muOS
  runs for a Netplay system tag, from the folder's `core.cfg` and the coredb
  default (`/run/muos/storage/info/manifest`, then
  `/opt/muos/share/info/manifest`, `core/<ns>/<system>.json`). muOS ROM folders
  are free-form, so map by `core.cfg`'s system field, not by folder name.
- **Build target.** One aarch64 engine for every muOS device (grout ships one
  arm64 binary). Use whichever of the `tg5040`/`h700` toolchains has the older
  glibc, after checking muOS's glibc (**verify**).
- **64-bit only.** muOS supports no 32-bit devices; `MUOS_ARCHITECTURE`'s
  armhf exists in the source but no muOS device uses it. So muOS needs
  nothing from the `my282` toolchain: its builds, cores and compatibility set
  are all aarch64 (`make app-muos`, `dist-muos`). A muOS device can still play
  an A30 or Mini Family peer, because the cores tested so far keep step
  between 64-bit and 32-bit builds.

### Launcher (`launcher/muos/`)

- **`firmware.sh`**: sets `NETPLAY_FIRMWARE=muos`, works out `NETPLAY_PAK`, and
  maps devices to platforms (below). It reads storage mounts from
  `/opt/muos/device/config/storage/{rom,sdcard}/mount`, following grout's lesson
  not to hardcode `/mnt/union` (Andromeda dropped it).
  - `NETPLAY_STATE`: `<rom mount>/MUOS/netplay`. That is outside the app folder,
    so updates keep it.
- **Device mapping**, by `/opt/muos/device/config/board/name`:

  | muOS devices | Platform |
  |---|---|
  | `rg*` (H700 Anbernics) | `h700` |
  | `tui-brick`, `tui-brick-pro` | `tg5040` |
  | `tui-spoon` (Smart Pro, **verify**) | `tg5040` |
  | `rk-*` | `my355`, as spruce's dArkMoss devices do (**verify** the SoC) |
  | `gcs-h36s`, `mgx-zero28`, `rg-vita-pro` | Leave out until identified |

- **`mux_launch.sh`**: the app entry, modelled on grout's and Onion's
  `launch.sh`.
  - Headers `# GRID:`/`# ICON:`, plus `mux_lang.ini` and a `glyph/`.
  - Sources `/opt/muos/script/var/func.sh` and sets `act_go`/governor.
  - Supports `--env` and `--ctl …` for tests and DevBridge.
  - Gets its own folder as `$1`.
- **`ra-hook.sh`**: shadows both binaries. Stash in `/tmp/netplay/ra/{retroarch,muxretro}`.
- **`retroarch.sh`** and **`pickles.sh`**: the shadows, sharing `pre-launch.sh`
  and `core-route.sh`. The NDS DraStic hooks (`ext-drastic*.sh`) are phase 6.
- **`wifi-platform.sh`**: add `np_is_muos`.
  - **Joining an ad hoc network**: use the spruce route. Add the network to the
    running supplicant at run time, never `save_config`, and remove it on
    leaving. muOS writes the supplicant config from `/opt/muos/config/network`,
    so a saved network would be lost anyway, but nothing should go stale.
  - **The DHCP client** is `dhcpcd`, not `udhcpc`.
  - **Network monitor**: check whether `settings/network/monitor` restarts the
    network under an ad hoc join (**verify**). If it does, hold it off for the
    session.
  - **Ad hoc hosting**: muOS ships no hostapd script. Netplay's own hostapd and
    udhcpd from the NextUI build should work (**verify** binaries and driver AP
    support per device).
- **Sleep**: `mususpend` SIGSTOPs the emulators and the session drops. While a
  session game runs, write the shim's PID to `/run/muos/idle_game_inhibit`.
  Pickles already does this for itself. Treat sleep as ending the session, as
  on spruce.

### Saves

- **Pickles** keeps SRAM in `/run/muos/storage/pickles/sram/<core>/` and states
  in `pickles/state`. It auto-loads a state unless given `--fresh`.
- **RetroArch** follows `/opt/muos/share/info/config/retroarch.cfg`.
- **Verify on device**, for both runtimes:
  - a guest's save stays byte-identical;
  - the host's save persists;
  - no frontend auto-state or auto-save restores into a session.

  `save-backup.sh` needs the muOS paths for both runtimes.

### Front end: open decision

| Option | Cost | Notes |
|---|---|---|
| **A. NextUI's `main.c` on muOS** | A spike of a day or two | Same hardware (h700, tg5040). Depends on whether NextUI's platform layer can run against muOS's SDL2 (fbdev/KMSDRM) and the `muOS-Keys` uinput pad. If it can, this is full feature parity at the lowest cost |
| **B. A new SDL2 C front end over `ctl`**, like `app/onion` | Medium | Onion's front end is about 2.6k lines on Miyoo-UI, which is SDL 1.2 only, so the widgets need rewriting. It is the cleanest fit for muOS |
| C. grout's stack (Go and gabagool) | High | A new language and toolchain for one firmware, and binaries of tens of MB. Worth copying grout's firmware table and input handling (`board/sdl_map`), not its UI |

Recommendation: spike A after the phase 3 session works. Fall back to B if
NextUI's platform code fights muOS's display or input.

## DevBridge on muOS

DevBridge is needed for performance testing. The harness uses:

- `OPEN_GAME`, `VERIFY_WAIT` and screenshots;
- `TRM` (a shell on the device);
- `check.sh`, which reads per-game logs for fps, checkpoints and desyncs;
- `frametime.sh` and `threadtime.sh`;
- `ctl.sh`.

What porting needs, cheapest first:

1. **Identity and paths** (`bin/paths.sh`):
   - Detect muOS by `/opt/muos`. The app lives in `MUOS/application/DevBridge`.
   - Report `platform=muos` plus the board name.
   - State goes in `<rom mount>/MUOS/devbridge`.
   - The app entry is `mux_launch.sh` (DevBridge's own `launch.sh` stays the
     body).
2. **SSH and SFTP**: adopt muOS's own. Web Services runs Dropbear and SFTP
   (`script/web/service.sh`). Fall back to DevBridge's bundled arm64 Dropbear and
   `gesftpserver`. Shell access and file transfer alone make `TRM`, log pulls,
   `ctl.sh` and `check.sh` usable. That is enough for phase 2 of the plan below.
3. **Input.** muOS feeds every program from the `muinput` uinput pad
   `muOS-Keys`, and `muinput --send` injects keys. Use that rather than a second
   virtual pad, so RetroArch and Pickles see player 1 (**verify** both runtimes).
4. **Launch control:**
   - `OPEN_GAME`: write the 9-line `/run/muos/content` (core from the folder's
     `core.cfg`), then let the frontend run it.
   - `OPEN_PAK`: write `/run/muos/application`.
   - Both need DevBridge's own screen to exit first, as on Onion. Find out how
     muxfrontend picks the request up (`safe_quit` and `/tmp/act_go`).
   - `QUIT_GAME`: `retroarch --command QUIT` for RetroArch. Pickles needs its own
     route, a signal or its command interface (**verify**).
   - Stay awake: write DevBridge's PID to `/run/muos/idle_sleep_inhibit`.
5. **Screenshots**: `script/mux/screenshot.sh`, or the DRM/fb capture DevBridge
   already uses on the same hardware.
6. **Status screen**: needs a UI, the same question as Netplay's front end. For
   now `mux_launch.sh` can turn the service on and off with no screen. The
   Netplay front end's toolkit, once chosen, draws it later.

Netplay's harness then needs `platform=muos` in `testing/devbridge/device/ctl.sh`
and `quit.sh`, the per-game log path, and references under
`refs/<platform>` only where a screen really differs.

## Phases and gates

1. **Inventory (on device, read-only).** Record for each device:
   - the muOS version, `board/name`, glibc version, and `file` and `ldd` on
     `/usr/bin/retroarch` and `muxretro`;
   - the RetroArch version, which runtime each target system defaults to, and
     the `core.cfg` contents for the smoke-suite ROM folders;
   - whether hostapd and the AP driver are present;
   - SSH and SFTP state;
   - `dlopen` of the existing `bin/h700/netplay_shim.so` and `bin/tg5040/netplay_shim.so`.

   Gate: a table of the facts above. Decide which runtime to target first,
   whichever your test systems default to.
2. **DevBridge basics.** Items 1–2 above, plus `ctl.sh` for muOS. Gate: SSH,
   SFTP, `TRM` and log pull from the rig.
3. **Hook and shim on one runtime, single device.**
   - Bring up `firmware.sh`, `ra-hook.sh` and the shadow; force the shim with
     `force-shim`.
   - Gate: a game plays exactly as stock (controls, sound, display, saves,
     exit, sleep); `ra-hook.sh down` restores stock; mountinfo is clean.
4. **Two-device LAN session, headless.**
   - Build `FIRMWARE=muos`. Arm sessions over SSH with `ctl host wifi` /
     `ctl join <ip>`.
   - Gate: smoke-suite shared-screen games (FC, SFC, MD) over house Wi-Fi, with
     guest saves untouched. Then muOS against NextUI on the same platform.
5. **The other runtime, link cores and DevBridge automation.**
   - Pickles or RetroArch, whichever was second.
   - Gambatte, gpSP and the paired cores.
   - DevBridge items 3–5, then the `.test` smoke suite with `check.sh` fps for
     performance.
6. **Front end, ad hoc, packaging.**
   - The UI spike and decision.
   - Ad hoc join, then hosting.
   - `make app-muos` / `dist-muos` (with `BETA=1`), producing `Netplay.muxapp`.
   - The `check-release.py` rules for muOS.
   - README, `docs/upcoming.md` and the device table in CLAUDE.md.
   - DS (`ext-drastic*`) after that.

Deploy to devices with the CLAUDE.md procedure (`ctl off` → mountinfo count 0 →
upload beside → swap) from phase 3 on.

## Decisions for you

- **Front end**: A (spike NextUI's UI) or B (a new SDL2 front end).
- **First runtime**: decided by the phase 1 inventory, unless you already know
  which one your devices use.
- **Devices**: which units, and how many, can be dedicated to muOS. A
  two-device session needs two muOS units, or one muOS unit against NextUI on
  the same platform.
- **Clones**: whether the shallow `../../muos-internal` clone should become a
  pinned full checkout.
