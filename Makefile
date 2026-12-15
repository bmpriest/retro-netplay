.PHONY: corecmp cores-gearsystem app-spruce dist-spruce udhcpd check-udhcpd cores-dsp check-dsp cores-nds check-nds drastic-radio dist dist-base dist-compatibility dist-full shim cores core-sources compatibility compatibility-sources compatibility-armv7 compatibility-aarch64 compatibility-spruce32 compatibility-spruce32-sources check-compatibility check-netplay-cores cores-gambatte cores-gambatte-dual cores-gpsp cores-mgba cores-mgba-dual mgba-pak gblc-pak app test test-gambatte-dual clean help nds-pak nds-wifi-hooks nds-wifi-paks nds-wifi-a30-pak varnish check-varnish
.PHONY: dist-complete rollback-sources rollback-cores cores-race cores-wswan-dual cores-gpsp-plus
.PHONY: cores-tgbdual cores-superwhizkid drastic-radio-armv7 cores-dsp-spruce app-onion dist-onion check-onion-app check-onion-cores app-muos dist-muos check-muos-app

# Set BETA=1 to stage side-by-side beta packages (Netplay-Beta.pak / App/Netplay-Beta)
# that coexist on the SD card alongside a release Netplay install.
BETA ?= 0
ifeq ($(BETA),1)
PAK            := Netplay-Beta.pak
BASE_ARCHIVE   := dist/Netplay-Beta.pak.zip
FULL_ARCHIVE   := dist/NextUI-Netplay-Beta-Complete.zip
SPRUCE_APP_DIR := Netplay-Beta
SPRUCE_ARCHIVE := dist/Spruce-Netplay-Beta-Complete.zip
ONION_APP_DIR  := Netplay-Beta
ONION_ARCHIVE  := dist/Onion-Netplay-Beta.zip
else
PAK            := Netplay.pak
BASE_ARCHIVE   := dist/Netplay.pak.zip
FULL_ARCHIVE   := dist/NextUI-Netplay-Complete.zip
SPRUCE_APP_DIR := Netplay
SPRUCE_ARCHIVE := dist/Spruce-Netplay-Complete.zip
ONION_APP_DIR  := Netplay
ONION_ARCHIVE  := dist/Onion-Netplay.zip
endif
COMPAT_ARCHIVE := dist/compatibility-cores.zip
BASE_STAGE     := dist/stage-base
COMPAT_STAGE   := dist/stage-compatibility
FULL_STAGE     := dist/stage-full
PLATFORMS  := tg5040 tg5050 my282 my355 h700
# The USB cable daemon: the Brick, and H700 as the USB host only (docs/cable.md).
CABLE_PLATFORMS := tg5040 h700

# build-platforms owns the image-digest/source-commit pairing for every target.
# Keep the sibling checkout as the convenient default, but allow CI and other
# workspaces to point at it without reproducing one developer's home directory.
# From the main checkout that is sbcs/build-platforms; from a worktree under
# .worktrees/<name>/ it sits two levels further up. Prefer whichever exists so
# the same command works in both, and fall back to the plain guess so a missing
# builder still reports the path it expected.
BUILDER_PATHS := $(abspath $(CURDIR)/../../build-platforms) $(abspath $(CURDIR)/../../../build-platforms)
BUILDER    ?= $(firstword $(wildcard $(BUILDER_PATHS)) $(firstword $(BUILDER_PATHS)))

# Varnish.pak, which draws the status icon and the quick menu, is bundled so the
# app can install it when either is switched on. Found the same way as the
# builder: a community-paks checkout beside my-paks.
VARNISH_PATHS := $(abspath $(CURDIR)/../../community-paks/nextui-varnish-pak) $(abspath $(CURDIR)/../../../community-paks/nextui-varnish-pak)
VARNISH    ?= $(firstword $(wildcard $(VARNISH_PATHS)) $(firstword $(VARNISH_PATHS)))
VARNISH_PLATFORMS := tg5040 tg5050 my355 h700

help:
	@echo "make shim    cross-build the shim for $(PLATFORMS) (needs docker)"
	@echo "make cores   build the patched gambatte + gpsp cores (needs docker)"
	@echo "make cores-gambatte-dual  build the experimental in-process dual Gambatte core"
	@echo "make cores-gearsystem     build Gearsystem 3.9.25 for Game Gear link (Gear-to-Gear) sessions"
	@echo "make cores-race           build RACE with the dual link and resync for Neo Geo Pocket link sessions"
	@echo "make cores-wswan-dual     build Beetle WonderSwan Dual (handheld-link-cores) for WonderSwan link sessions"
	@echo "make cores-gpsp-plus      build gpSP Plus (Ninoh-FOX), the GBA engine for every device and the Miyoo Minis"
	@echo "make cores-tgbdual        build TGB Dual for Game Boy link sessions (both consoles in one core)"
	@echo "make gblc-pak  build a standalone my282 GBLC emulator test pak"
	@echo "make nds-pak   build a standalone DraStic NDS pak for my282 (Miyoo A30)"
	@echo "make nds-wifi-paks  build trace-hook NDS paks for A30 and TrimUI Brick"
	@echo "make compatibility  build nine pinned cores for ARMv7 + AArch64"
	@echo "make compatibility-spruce32  build the ARMv7 set matching spruce's 32-bit RetroArch cores"
	@echo "make core-sources  fetch pinned core sources and apply tracked patches"
	@echo "make app     build the session-setup app (needs docker + NEXTUI)"
	@echo "make app-spruce  build the app for spruce ($(SPRUCE_PLATFORMS))"
	@echo "make dist-spruce  create Spruce-Netplay-Complete.zip (App/Netplay)"
	@echo "make app-onion  build the engine and Miyoo-UI front end for Onion/RedOnion (MUI_DIR=Miyoo-UI checkout)"
	@echo "make dist-onion  create Onion-Netplay.zip (App/Netplay)"
	@echo "make app-muos   build the muOS front end and engine ($(MUOS_PLATFORMS); MUOS_PLATFORMS=h700 for one)"
	@echo "make dist-muos  create muOS-Netplay.muxapp (MUOS/application/Netplay; BETA=1 for Netplay-Beta)"
	@echo "make dist-complete  build and validate both firmware Complete archives"
	@echo "make release  from a clean commit: rebuild the apps and shims, then package and check all three zips"
	@echo "make cores-dsp  build DSP.pak (DSperate, NDS local wireless) for $(DSP_PLATFORMS)"
	@echo "make cores-nds  build the NDS.pak (DraStic) local wireless overlay for $(NDS_PLATFORMS)"
	@echo "make varnish build the bundled Varnish.pak for $(VARNISH_PLATFORMS) (needs docker)"
	@echo "make test    run the host test suites"
	@echo "make dist    create Netplay.pak.zip, compatibility-cores.zip and NextUI-Netplay-Complete.zip"
	@echo "make clean   remove dist/"

###########################################################

# Every shim and app binary carries the commit it was built from
# (shim/build_stamp.h); check-release.py refuses a zip whose binaries were
# not built from the commit it checks out, uncommitted changes included.
# dist-* package whatever bin/ holds, so build every platform first.
stamp-commit:
	@c=$$(git rev-parse HEAD); [ -z "$$(git status --porcelain --untracked-files=no)" ] || c=$$c-dirty; \
	 printf '#define NETPLAY_BUILD "netplay-build:%s"\n' "$$c" > shim/build_commit.h.tmp; \
	 cmp -s shim/build_commit.h.tmp shim/build_commit.h 2>/dev/null && rm -f shim/build_commit.h.tmp || \
	 mv shim/build_commit.h.tmp shim/build_commit.h
.PHONY: stamp-commit

shim: stamp-commit
	@for p in $(PLATFORMS); do \
		echo "== shim $$p"; \
		$(MAKE) -s -C "$(BUILDER)" build PLATFORM=$$p PROJECT="$$PWD" \
			CMD='sh -c "cd shim && make PLATFORM='$$p'"' || exit 1; \
	done
	@ls -la bin/*/netplay_shim.so | awk '{printf "   %-46s %s bytes\n", $$NF, $$5}'

# Cores the pak ships in place of NextUI's.
#
#  gambatte - NextUI builds it without HAVE_NETWORK, so Game Link is compiled
#             out entirely and no configuration can reach it. Plus a serial
#             receive deadline (cores/patches/).
#  gpsp     - the two RFU fixes from the original pak: disconnect handling and
#             a packet queue deep enough for TCP's bursty delivery.
#
# Both are the same upstream sources NextUI uses; only the build differs.
CORE_SRC_ROOT ?= .cache/cores
GAMBATTE_SRC := $(CORE_SRC_ROOT)/gambatte
GAMBATTE_DUAL_SRC := $(CORE_SRC_ROOT)/gambatte-dual
GPSP_SRC     := $(CORE_SRC_ROOT)/gpsp
GAMBATTE_REPO := https://github.com/bmpriest/gambatte-libretro.git
GAMBATTE_REV  := b6a7f6facc51fac98db9c72624a8b8c14e728ab6
GPSP_REPO     := https://github.com/libretro/gpsp.git
GPSP_REV      := 5819380c2ffb0900219d700a382ee68c464ebb99
GPSP_PATCHES := cores/patches/gpsp-platforms.patch cores/patches/gpsp-001-rfu-disconnect.patch cores/patches/gpsp-002-rfu-queue-size.patch cores/patches/gpsp-003-netplay-version.patch
GAMBATTE_STAMP := $(GAMBATTE_SRC)/.netplay-fork-$(GAMBATTE_REV)
GAMBATTE_DUAL_STAMP := $(GAMBATTE_DUAL_SRC)/.netplay-fork-$(GAMBATTE_REV)
GPSP_STAMP := $(GPSP_SRC)/.netplay-patched-$(GPSP_REV)

#  mgba - carries a working lockstep cable in core code, but the libretro build
#         does not compile the two SIO drivers that use it. We add them; that is
#         the whole of this change for the single core. Pinned to the revision
#         NextUI 6.15.0 ships (0.11-1-7a12d6d, read from its cores) and built the
#         way it builds it: CMake, with its per-CPU flags (cores/build-mgba.sh).
MGBA_SRC  := $(CORE_SRC_ROOT)/mgba
MGBA_REPO := https://github.com/libretro/mgba
MGBA_REV  := 7a12d6d4b9acb14c0ae62c9166b6a2f3d08007f6
MGBA_DUAL_FRONTEND := cores/mgba/libretro_dual.c
MGBA_PATCHES := cores/patches/mgba-001-build-lockstep-drivers.patch cores/patches/mgba-002-dual-frontend.patch
MGBA_STAMP := $(MGBA_SRC)/.netplay-patched-$(MGBA_REV)

FCEUMM_SRC := $(CORE_SRC_ROOT)/fceumm
PICODRIVE_SRC := $(CORE_SRC_ROOT)/picodrive
SNES9X_SRC := $(CORE_SRC_ROOT)/snes9x
SUPAFAUST_SRC := $(CORE_SRC_ROOT)/mednafen_supafaust
PCSX_SRC := $(CORE_SRC_ROOT)/pcsx_rearmed
# Compatibility cores we do not patch are pinned to the revisions spruce ships
# (prebuilt in the spruceOS repo, updated only on demand), so a compatibility
# session plays the same game spruce's own RetroArch would.
#
# Two pin sets, named for the spruce core directory each one matches:
#
#   (none)     RetroArch/.retroarch/cores64, as of bd606af63 (2025-05-31). The
#              aarch64 set, and also the armv7 set the NextUI A30 ships: the two
#              must share revisions, or an A30 and a Brick have no common
#              fallback to negotiate.
#   _SPRUCE32  RetroArch/.retroarch/cores, the 32-bit RetroArch's (ra32.*):
#              A30, Miyoo Mini, and any 64-bit device set to raBuild=32-bit.
#              As of f033f8ee8/109ebc490 (2025-10-08, restored 2026-01-02) every
#              core here is a different revision from cores64. Built for armv7
#              only, into dist/compatibility-spruce32/armv7.
FCEUMM_REV := 3544ff567ecc417c170641587083b976739ef9db
PICODRIVE_REV := 7102a71ba632915563529d504469094792f777a8
SNES9X_REV := 49f484569ff2aec7ff08e7598a97d6c9e6eae72d
SUPAFAUST_REV := e25f66765938d33f9ad5850e8d6cd597e55b7299
PCSX_REV := febf2246848efb8937ab24c562bba20107bb46f0
FCEUMM_REV_SPRUCE32 := 5cd4a43e16a7f3cd35628d481c347a0a98cfdfa2
PICODRIVE_REV_SPRUCE32 := 975cdafb613e84e305f87b43e70d1e19df7e60e0
SUPAFAUST_REV_SPRUCE32 := 75c658cce454e58ae04ea252f53a31c60d61548e
PCSX_REV_SPRUCE32 := 228c14e10e9a8fae0ead8adf30daad2cdd8655b9
SPRUCE32_SRC := $(CORE_SRC_ROOT)/spruce32
# The cores put `git describe`/`rev-parse --short` into library_version (and
# pcsx into its state header). spruce's come from libretro's buildbot: a clone
# with no tags and 7-digit hashes. Match it, since RetroArch netplay compares
# version strings exactly.
COMPAT_GIT_LIKE_BUILDBOT = git -C "$(1)" config core.abbrev 7 && \
	git -C "$(1)" tag -l | xargs -r git -C "$(1)" tag -d >/dev/null

core-sources: $(GAMBATTE_STAMP) $(GPSP_STAMP)

compatibility-sources: core-sources $(FCEUMM_SRC)/.compat-pinned-$(FCEUMM_REV) \
	$(PICODRIVE_SRC)/.compat-pinned-$(PICODRIVE_REV) $(SNES9X_SRC)/.compat-pinned-$(SNES9X_REV) \
	$(SUPAFAUST_SRC)/.compat-pinned-$(SUPAFAUST_REV) $(PCSX_SRC)/.compat-pinned-$(PCSX_REV)

compatibility-spruce32-sources: core-sources \
	$(SPRUCE32_SRC)/fceumm/.compat-pinned-$(FCEUMM_REV_SPRUCE32) \
	$(SPRUCE32_SRC)/picodrive/.compat-pinned-$(PICODRIVE_REV_SPRUCE32) \
	$(SPRUCE32_SRC)/mednafen_supafaust/.compat-pinned-$(SUPAFAUST_REV_SPRUCE32) \
	$(SPRUCE32_SRC)/pcsx_rearmed/.compat-pinned-$(PCSX_REV_SPRUCE32)

# compat_source <dir>,<repo>,<rev>[,<patch>,<submodule update args>]
define compat_source
$(1)/.compat-pinned-$(3): $(4)
	@rm -rf "$(1)"
	@mkdir -p "$(dir $(1))"
	@git clone -q $(2) "$(1)"
	@git -C "$(1)" checkout -q $(3)
	@$(call COMPAT_GIT_LIKE_BUILDBOT,$(1))
	$(if $(5),@git -C "$(1)" submodule update --init $(5))
	$(if $(4),@for p in $(4); do patch -s -d "$(1)" -p1 < "$$$$p" || exit 1; done)
	@touch "$$@"
endef

FCEUMM_REPO := https://github.com/libretro/libretro-fceumm.git
SUPAFAUST_REPO := https://github.com/libretro/supafaust.git
PCSX_REPO := https://github.com/libretro/pcsx_rearmed.git
PCSX_PATCH := cores/patches/pcsx-rearmed-old-arm-hwcap.patch \
              cores/patches/pcsx-rearmed-savestate-heap-garbage.patch
PICODRIVE_PATCH := cores/patches/picodrive-old-arm-hwcap.patch

$(eval $(call compat_source,$(FCEUMM_SRC),$(FCEUMM_REPO),$(FCEUMM_REV)))
$(eval $(call compat_source,$(SNES9X_SRC),https://github.com/libretro/snes9x.git,$(SNES9X_REV)))
$(eval $(call compat_source,$(SUPAFAUST_SRC),$(SUPAFAUST_REPO),$(SUPAFAUST_REV)))
$(eval $(call compat_source,$(PICODRIVE_SRC),https://github.com/irixxxx/picodrive.git,$(PICODRIVE_REV),$(PICODRIVE_PATCH),--recursive))
# Netplay's own PCSX build only (spruce's 32-bit one stays as spruce ships it):
# exact state loads, the psxclock 'auto-exact' that NPF_PCSX_EXACT_CLOCK
# announces, and faster saves/loads for the rollback ring (a compact layout
# for the same-instance savestate context, which never leaves the process).
PCSX_NETPLAY_PATCH := $(PCSX_PATCH) cores/patches/rollback/pcsx-rearmed-001-exact-loads.patch \
                      cores/patches/rollback/pcsx-rearmed-002-auto-exact-clock.patch \
                      cores/patches/rollback/pcsx-rearmed-003-fast-states.patch
$(eval $(call compat_source,$(PCSX_SRC),$(PCSX_REPO),$(PCSX_REV),$(PCSX_NETPLAY_PATCH),frontend/libpicofe))
# 975cdaf is a merge of irixxxx's tree into libretro's fork, so it exists only there.
$(eval $(call compat_source,$(SPRUCE32_SRC)/fceumm,$(FCEUMM_REPO),$(FCEUMM_REV_SPRUCE32)))
$(eval $(call compat_source,$(SPRUCE32_SRC)/mednafen_supafaust,$(SUPAFAUST_REPO),$(SUPAFAUST_REV_SPRUCE32)))
$(eval $(call compat_source,$(SPRUCE32_SRC)/picodrive,https://github.com/libretro/picodrive.git,$(PICODRIVE_REV_SPRUCE32),$(PICODRIVE_PATCH),--recursive))
$(eval $(call compat_source,$(SPRUCE32_SRC)/pcsx_rearmed,$(PCSX_REPO),$(PCSX_REV_SPRUCE32),$(PCSX_PATCH),frontend/libpicofe))

# The same pins with cores/patches/rollback applied: builds whose save and
# load round-trip exactly, for rollback (docs/analysis/rollback.md). Kept apart
# from the compatibility set, which must stay what spruce's RetroArch runs: a
# patch that adds a field to a state changes its size.
ROLLBACK_SRC := $(CORE_SRC_ROOT)/rollback
SUPAFAUST_ROLLBACK_PATCH := cores/patches/rollback/supafaust-001-dsp-timestamp-state.patch \
                            cores/patches/rollback/supafaust-002-skip-undisplayed-frames.patch
$(eval $(call compat_source,$(ROLLBACK_SRC)/mednafen_supafaust,$(SUPAFAUST_REPO),$(SUPAFAUST_REV),$(SUPAFAUST_ROLLBACK_PATCH)))

rollback-sources: $(ROLLBACK_SRC)/mednafen_supafaust/.compat-pinned-$(SUPAFAUST_REV)

rollback-cores: rollback-sources
	@$(MAKE) -s -C "$(BUILDER)" build PLATFORM=tg5040 PROJECT="$$PWD" \
		CMD='sh cores/build-compat.sh aarch64 rollback'

$(GAMBATTE_STAMP):
	@rm -rf "$(GAMBATTE_SRC)"
	@mkdir -p "$(CORE_SRC_ROOT)"
	@git clone -q "$(GAMBATTE_REPO)" "$(GAMBATTE_SRC)"
	@git -C "$(GAMBATTE_SRC)" checkout -q "$(GAMBATTE_REV)"
	@touch "$@"

$(GAMBATTE_DUAL_STAMP): $(GAMBATTE_STAMP)
	@rm -rf "$(GAMBATTE_DUAL_SRC)"
	@cp -a "$(GAMBATTE_SRC)" "$(GAMBATTE_DUAL_SRC)"
	@touch "$@"

$(GPSP_STAMP): $(GPSP_PATCHES)
	@rm -rf "$(GPSP_SRC)"
	@mkdir -p "$(CORE_SRC_ROOT)"
	@git clone -q "$(GPSP_REPO)" "$(GPSP_SRC)"
	@git -C "$(GPSP_SRC)" checkout -q "$(GPSP_REV)"
	@patch -d "$(GPSP_SRC)" -p1 < cores/patches/gpsp-platforms.patch
	@patch -d "$(GPSP_SRC)" -p1 < cores/patches/gpsp-001-rfu-disconnect.patch
	@patch -d "$(GPSP_SRC)" -p1 < cores/patches/gpsp-002-rfu-queue-size.patch
	@patch -d "$(GPSP_SRC)" -p1 < cores/patches/gpsp-003-netplay-version.patch
	@touch "$@"

GEARSYSTEM_SRC   := $(CORE_SRC_ROOT)/gearsystem
GEARSYSTEM_REPO  := https://github.com/drhelius/Gearsystem.git
GEARSYSTEM_REV   := 9421f004
GEARSYSTEM_PATCH := cores/patches/gearsystem-001-linked-console-ram.patch
GEARSYSTEM_STAMP := $(GEARSYSTEM_SRC)/.netplay-patched-$(GEARSYSTEM_REV)

# Gearsystem 3.9.25: Gear-to-Gear inside one core (two consoles and the cable).
$(GEARSYSTEM_STAMP): $(GEARSYSTEM_PATCH)
	@rm -rf "$(GEARSYSTEM_SRC)"
	@mkdir -p "$(CORE_SRC_ROOT)"
	@git clone -q "$(GEARSYSTEM_REPO)" "$(GEARSYSTEM_SRC)"
	@git -C "$(GEARSYSTEM_SRC)" checkout -q "$(GEARSYSTEM_REV)"
	@patch -d "$(GEARSYSTEM_SRC)" -p1 < $(GEARSYSTEM_PATCH)
	@touch "$@"

# The Game Gear link engine (gearsystem-link): a Netplay implementation core
# like the paired Gambatte, one build per word size for every platform.
GEARSYSTEM_LINK_CORE   := dist/cores-experimental/aarch64/gearsystem_link_libretro.so
GEARSYSTEM_LINK_CORE32 := dist/cores-experimental/armv7/gearsystem_link_libretro.so
cores-gearsystem: $(GEARSYSTEM_STAMP)
	@echo "== gearsystem-link aarch64"
	@$(MAKE) -s -C "$(BUILDER)" build PLATFORM=tg5040 PROJECT="$$PWD" \
		CMD="sh cores/build-gearsystem.sh aarch64 $(GEARSYSTEM_SRC) $(GEARSYSTEM_LINK_CORE)"
	@echo "== gearsystem-link armv7"
	@$(MAKE) -s -C "$(BUILDER)" build PLATFORM=my282 PROJECT="$$PWD" \
		CMD="sh cores/build-gearsystem.sh armv7 $(GEARSYSTEM_SRC) $(GEARSYSTEM_LINK_CORE32)"
	@for c in $(GEARSYSTEM_LINK_CORE) $(GEARSYSTEM_LINK_CORE32); do \
		printf "   %s  %s  link=%s\n" "$$c" "$$(strings -n 6 $$c | grep -m1 -E '^3\.9\.[0-9]+')" \
			"$$(strings $$c | grep -c gearsystem_link_enable)"; \
	done

# superwhizkid (Gamate). Two builds from one pinned, patched source: the link
# build (its cable over netpacket, one Gamate per device: the link path) and
# the paired build (both Gamates and the cable in one core, played shared
# screen, with rollback). Netplay's own on every firmware.
SUPERWHIZKID_SRC    := $(CORE_SRC_ROOT)/superwhizkid
SUPERWHIZKID_REPO   := https://github.com/ryanmsartor/superwhizkid.git
SUPERWHIZKID_REV    := 9ff32b3f7c9fc69ba14e3fabf16f8e56f0e8b979
SUPERWHIZKID_PATCH  := cores/patches/superwhizkid-001-paired.patch
SUPERWHIZKID_STAMP  := $(SUPERWHIZKID_SRC)/.netplay-patched-$(SUPERWHIZKID_REV)
SUPERWHIZKID_CORE   := dist/cores-experimental/aarch64/superwhizkid_libretro.so
SUPERWHIZKID_CORE32 := dist/cores-experimental/armv7/superwhizkid_libretro.so
SUPERWHIZKID_DUAL_CORE   := dist/cores-experimental/aarch64/superwhizkid_dual_libretro.so
SUPERWHIZKID_DUAL_CORE32 := dist/cores-experimental/armv7/superwhizkid_dual_libretro.so

$(SUPERWHIZKID_STAMP): $(SUPERWHIZKID_PATCH)
	@rm -rf "$(SUPERWHIZKID_SRC)"
	@mkdir -p "$(CORE_SRC_ROOT)"
	@git clone -q "$(SUPERWHIZKID_REPO)" "$(SUPERWHIZKID_SRC)"
	@git -C "$(SUPERWHIZKID_SRC)" checkout -q "$(SUPERWHIZKID_REV)"
	@patch -s -d "$(SUPERWHIZKID_SRC)" -p1 < $(SUPERWHIZKID_PATCH)
	@touch $@

cores-superwhizkid: $(SUPERWHIZKID_STAMP)
	@echo "== superwhizkid aarch64"
	@$(MAKE) -s -C "$(BUILDER)" build PLATFORM=tg5040 PROJECT="$$PWD" \
		CMD="sh cores/build-superwhizkid.sh aarch64 $(SUPERWHIZKID_SRC) $(SUPERWHIZKID_CORE) $(SUPERWHIZKID_DUAL_CORE)"
	@echo "== superwhizkid armv7"
	@$(MAKE) -s -C "$(BUILDER)" build PLATFORM=my282 PROJECT="$$PWD" \
		CMD="sh cores/build-superwhizkid.sh armv7 $(SUPERWHIZKID_SRC) $(SUPERWHIZKID_CORE32) $(SUPERWHIZKID_DUAL_CORE32)"
	@ls -la $(SUPERWHIZKID_CORE) $(SUPERWHIZKID_CORE32) $(SUPERWHIZKID_DUAL_CORE) $(SUPERWHIZKID_DUAL_CORE32) | awk '{printf "   %-58s %s bytes\n", $$NF, $$5}'

# RACE (Neo Geo Pocket) with Ninoh-FOX's dual link plus Netplay's resync:
# both consoles on each device, buttons over netpacket (the link path).
RACE_SRC         := $(CORE_SRC_ROOT)/race
RACE_REPO        := https://github.com/Ninoh-FOX/RACE.git
RACE_REV         := 08f40c769de928edf4f16bf017ea2fa8da943b21
RACE_PATCH       := cores/patches/race-001-dual-resync.patch
RACE_STAMP       := $(RACE_SRC)/.netplay-patched-$(RACE_REV)
RACE_DUAL_CORE   := dist/cores-experimental/aarch64/race_dual_libretro.so
RACE_DUAL_CORE32 := dist/cores-experimental/armv7/race_dual_libretro.so

$(RACE_STAMP): $(RACE_PATCH)
	@rm -rf "$(RACE_SRC)"
	@mkdir -p "$(CORE_SRC_ROOT)"
	@git clone -q "$(RACE_REPO)" "$(RACE_SRC)"
	@git -C "$(RACE_SRC)" checkout -q "$(RACE_REV)"
	@patch -d "$(RACE_SRC)" -p1 < $(RACE_PATCH)
	@touch "$@"

cores-race: $(RACE_STAMP)
	@echo "== race-dual aarch64"
	@$(MAKE) -s -C "$(BUILDER)" build PLATFORM=tg5040 PROJECT="$$PWD" \
		CMD="sh cores/build-race.sh aarch64 $(RACE_SRC) $(RACE_DUAL_CORE)"
	@echo "== race-dual armv7"
	@$(MAKE) -s -C "$(BUILDER)" build PLATFORM=my282 PROJECT="$$PWD" \
		CMD="sh cores/build-race.sh armv7 $(RACE_SRC) $(RACE_DUAL_CORE32)"
	@for c in $(RACE_DUAL_CORE) $(RACE_DUAL_CORE32); do \
		printf "   %s  %s  resync=%s\n" "$$c" "$$(strings $$c | grep -m1 -E 'netplay[0-9]')" \
			"$$(strings $$c | grep -c 'back in sync')"; \
	done

# gpSP Plus (Ninoh-FOX): the GBA engine every device can fall back to, and
# the one the Miyoo Minis always run. Its Cable Link runs every player's GBA
# on each device (2-4) and sends only buttons over netpacket (the link path).
# Pinned to the commit of its v1.2.1 release, which played Brick + Mini Flip.
GPSP_PLUS_SRC    := $(CORE_SRC_ROOT)/gpsp-plus
GPSP_PLUS_REPO   := https://github.com/Ninoh-FOX/gpsp.git
GPSP_PLUS_REV    := c240340
GPSP_PLUS_STAMP  := $(GPSP_PLUS_SRC)/.netplay-$(GPSP_PLUS_REV)
# Its dual cable also finds the other consoles' games inside zips, in the
# folders the shim names (GPSP_DUAL_ROM_DIRS); cores/tests/gpspzip.sh.
GPSP_PLUS_PATCHES := cores/patches/gpsp-plus-001-dual-zip.patch
GPSP_PLUS_CORE   := dist/cores-experimental/aarch64/gpsp_plus_libretro.so
GPSP_PLUS_CORE32 := dist/cores-experimental/armv7/gpsp_plus_libretro.so

$(GPSP_PLUS_STAMP): $(GPSP_PLUS_PATCHES)
	@rm -rf "$(GPSP_PLUS_SRC)"
	@mkdir -p "$(CORE_SRC_ROOT)"
	@git clone -q "$(GPSP_PLUS_REPO)" "$(GPSP_PLUS_SRC)"
	@git -C "$(GPSP_PLUS_SRC)" checkout -q "$(GPSP_PLUS_REV)"
	@for p in $(GPSP_PLUS_PATCHES); do patch -d "$(GPSP_PLUS_SRC)" -p1 < "$$p" || exit 1; done
	@touch "$@"

cores-gpsp-plus: $(GPSP_PLUS_STAMP)
	@echo "== gpsp-plus aarch64"
	@$(MAKE) -s -C "$(BUILDER)" build PLATFORM=tg5040 PROJECT="$$PWD" \
		CMD="sh cores/build-gpsp-plus.sh aarch64 $(GPSP_PLUS_SRC) $(GPSP_PLUS_CORE)"
	@echo "== gpsp-plus armv7"
	@$(MAKE) -s -C "$(BUILDER)" build PLATFORM=my282 PROJECT="$$PWD" \
		CMD="sh cores/build-gpsp-plus.sh armv7 $(GPSP_PLUS_SRC) $(GPSP_PLUS_CORE32)"
	@for c in $(GPSP_PLUS_CORE) $(GPSP_PLUS_CORE32); do \
		printf "   %s  dual=%s\n" "$$c" "$$(strings $$c | grep -c gpsp_cable_players)"; \
	done

# Beetle WonderSwan Dual (Squirbie's handheld-link-cores 1.9-os4): two
# WonderSwans and the cable in one core, played shared screen. Their patches
# are fetched at a pinned commit and applied in name order, as their README
# says. Built for aarch64 and armv7 (the armv7 build for 32-bit devices'
# compatibility set; two consoles cost ~6.6 ms a frame on a Brick, so whether
# a 32-bit device keeps 60 fps is measured, not assumed).
WSWAN_DUAL_SRC   := $(CORE_SRC_ROOT)/beetle-wswan-dual
WSWAN_DUAL_REPO  := https://github.com/libretro/beetle-wswan-libretro.git
WSWAN_DUAL_REV   := 4b01295838ea89e3f1355bbe4cb5cf98aa6108cd
HLC_SRC          := $(CORE_SRC_ROOT)/handheld-link-cores
HLC_REPO         := https://github.com/Squirbie/handheld-link-cores.git
HLC_REV          := db00c5f
# Netplay's own fixes on top of handheld-link-cores' patches.
WSWAN_DUAL_PATCH := cores/patches/wswan-dual-001-atomic-load.patch
WSWAN_DUAL_STAMP := $(WSWAN_DUAL_SRC)/.netplay-patched-$(WSWAN_DUAL_REV)-$(HLC_REV)
WSWAN_DUAL_CORE  := dist/cores-experimental/aarch64/mednafen_wswan_dual_libretro.so
WSWAN_DUAL_CORE32 := dist/cores-experimental/armv7/mednafen_wswan_dual_libretro.so

$(WSWAN_DUAL_STAMP): $(WSWAN_DUAL_PATCH)
	@rm -rf "$(WSWAN_DUAL_SRC)" "$(HLC_SRC)"
	@mkdir -p "$(CORE_SRC_ROOT)"
	@git clone -q "$(HLC_REPO)" "$(HLC_SRC)"
	@git -C "$(HLC_SRC)" checkout -q "$(HLC_REV)"
	@git clone -q "$(WSWAN_DUAL_REPO)" "$(WSWAN_DUAL_SRC)"
	@git -C "$(WSWAN_DUAL_SRC)" checkout -q "$(WSWAN_DUAL_REV)"
	@for p in "$(HLC_SRC)"/cores/wswan-mednafen-dual/patches/*.patch; do \
		patch -s -d "$(WSWAN_DUAL_SRC)" -p1 < "$$p" || exit 1; \
	done
	@patch -s -d "$(WSWAN_DUAL_SRC)" -p1 < $(WSWAN_DUAL_PATCH)
	@touch "$@"

cores-wswan-dual: $(WSWAN_DUAL_STAMP)
	@echo "== wswan-dual aarch64"
	@$(MAKE) -s -C "$(BUILDER)" build PLATFORM=tg5040 PROJECT="$$PWD" \
		CMD="sh cores/build-wswan-dual.sh aarch64 $(WSWAN_DUAL_SRC) $(WSWAN_DUAL_CORE)"
	@echo "== wswan-dual armv7"
	@$(MAKE) -s -C "$(BUILDER)" build PLATFORM=my282 PROJECT="$$PWD" \
		CMD="sh cores/build-wswan-dual.sh armv7 $(WSWAN_DUAL_SRC) $(WSWAN_DUAL_CORE32)"
	@for c in $(WSWAN_DUAL_CORE) $(WSWAN_DUAL_CORE32); do \
		printf "   %s  %s\n" "$$c" "$$(strings $$c | grep -m1 'netplay1')"; \
	done

TGBDUAL_SRC   := $(CORE_SRC_ROOT)/tgbdual
TGBDUAL_REPO  := https://github.com/libretro/tgbdual-libretro.git
TGBDUAL_REV   := 0392c9c4
TGBDUAL_PATCH := cores/patches/tgbdual-001-vframe-overrun.patch
TGBDUAL_STAMP := $(TGBDUAL_SRC)/.netplay-patched-$(TGBDUAL_REV)

# TGB Dual: two Game Boys and the link cable inside one core.
$(TGBDUAL_STAMP): $(TGBDUAL_PATCH)
	@rm -rf "$(TGBDUAL_SRC)"
	@mkdir -p "$(CORE_SRC_ROOT)"
	@git clone -q "$(TGBDUAL_REPO)" "$(TGBDUAL_SRC)"
	@git -C "$(TGBDUAL_SRC)" checkout -q "$(TGBDUAL_REV)"
	@patch -d "$(TGBDUAL_SRC)" -p1 < $(TGBDUAL_PATCH)
	@touch "$@"

# The Game Boy link engine tgbdual: a Netplay implementation core like
# Gear-to-Gear's Gearsystem, one build per word size for every platform.
TGBDUAL_CORE   := dist/cores-experimental/aarch64/tgbdual_libretro.so
TGBDUAL_CORE32 := dist/cores-experimental/armv7/tgbdual_libretro.so
cores-tgbdual: $(TGBDUAL_STAMP)
	@echo "== tgbdual aarch64"
	@$(MAKE) -s -C "$(BUILDER)" build PLATFORM=tg5040 PROJECT="$$PWD" \
		CMD="sh cores/build-tgbdual.sh aarch64 $(TGBDUAL_SRC) $(TGBDUAL_CORE)"
	@echo "== tgbdual armv7"
	@$(MAKE) -s -C "$(BUILDER)" build PLATFORM=my282 PROJECT="$$PWD" \
		CMD="sh cores/build-tgbdual.sh armv7 $(TGBDUAL_SRC) $(TGBDUAL_CORE32)"
	@for c in $(TGBDUAL_CORE) $(TGBDUAL_CORE32); do \
		printf "   %s  %s\n" "$$c" "$$(strings -n 6 $$c | grep -m1 -E '^v0\.8\.[0-9]+')"; \
	done

$(MGBA_STAMP): $(MGBA_PATCHES) $(MGBA_DUAL_FRONTEND) shim/include/gambatte_dual.h
	@rm -rf "$(MGBA_SRC)"
	@mkdir -p "$(CORE_SRC_ROOT)"
	@git clone -q "$(MGBA_REPO)" "$(MGBA_SRC)"
	@git -C "$(MGBA_SRC)" checkout -q "$(MGBA_REV)"
	@patch -d "$(MGBA_SRC)" -p1 < cores/patches/mgba-001-build-lockstep-drivers.patch
	@cp "$(MGBA_DUAL_FRONTEND)" "$(MGBA_SRC)/src/platform/libretro/libretro_dual.c"
	@cp "shim/include/gambatte_dual.h" "$(MGBA_SRC)/src/platform/libretro/gambatte_dual.h"
	@patch -d "$(MGBA_SRC)" -p1 < cores/patches/mgba-002-dual-frontend.patch
	@touch "$@"

# The `platform=` string is not our platform id - it selects a branch inside the
# core's own Makefile, and an unrecognised one can silently fall through to
# Windows. Our tracked patches add tg5040/tg5050/my282; the two newer aarch64
# targets borrow the branch matching their CPU family. Determinism does not enter into it
# - both these cores are link-cable only, where each device runs its own
# console and no state is ever compared.
define core_build
	@for p in $(PLATFORMS); do \
			echo "== $(1) $$p"; \
			mkdir -p dist/cores/$$p; \
			bp=$$p; case $$p in my355) bp=tg5050 ;; h700) bp=tg5040 ;; esac; \
			$(MAKE) -s -C "$(BUILDER)" build PLATFORM=$$p PROJECT="$$PWD" \
				CMD="make -C $(2) $(3) platform=$$bp clean >/dev/null 2>&1 && \
				make -C $(2) $(3) platform=$$bp -j4 && \
				cp $(2)/$(1)_libretro.so dist/cores/$$p/" || exit 1; \
		done
endef

cores: core-sources cores-gambatte cores-gambatte-dual cores-gpsp cores-gearsystem

cores-gambatte:
	@test -d "$(GAMBATTE_SRC)" || { echo "missing $(GAMBATTE_SRC)"; exit 1; }
	$(call core_build,gambatte,$(GAMBATTE_SRC),-f Makefile.libretro HAVE_NETWORK=1)
	@for p in $(PLATFORMS); do \
		printf "   %-7s %s  link=%s\n" "$$p" \
			"$$(strings -n 6 dist/cores/$$p/gambatte_libretro.so | grep -m1 '^v0\.5\.0')" \
			"$$(strings -n 6 dist/cores/$$p/gambatte_libretro.so | grep -c gambatte_gb_link_mode)"; \
	done
	@mkdir -p dist/compatibility/armv7 dist/compatibility/aarch64
	@#  armv7 only when my282 was among PLATFORMS: an aarch64-only build (no
	@#  my282 toolchain on this machine) still gets its compatibility copy;
	@#  check-compatibility refuses a release without the armv7 one.
	@if [ -f dist/cores/my282/gambatte_libretro.so ]; then \
		cp dist/cores/my282/gambatte_libretro.so dist/compatibility/armv7/; \
	else echo "   (no my282 gambatte: armv7 compatibility copy skipped)"; fi
	@cp dist/cores/tg5040/gambatte_libretro.so dist/compatibility/aarch64/
	@echo "   (link=0 means HAVE_NETWORK did not take - stock NextUI gambatte reads 0)"

# The dual build is a Netplay implementation core, not a compatibility core.
# It is selected only for same-ROM instanced Gambatte sessions; ordinary link
# play continues to use the network-capable single-console build above.
cores-gambatte-dual: $(GAMBATTE_DUAL_STAMP)
	@for p in $(PLATFORMS); do \
		echo "== gambatte-dual $$p"; \
		mkdir -p dist/cores-experimental/$$p; \
		bp=$$p; case $$p in my355) bp=tg5050 ;; h700) bp=tg5040 ;; esac; \
		$(MAKE) -s -C "$(BUILDER)" build PLATFORM=$$p PROJECT="$$PWD" \
			CMD="make -C $(GAMBATTE_DUAL_SRC) -f Makefile.libretro HAVE_NETWORK=1 NETPLAY_DUAL_INSTANCE=1 platform=$$bp clean >/dev/null 2>&1 && \
				make -C $(GAMBATTE_DUAL_SRC) -f Makefile.libretro HAVE_NETWORK=1 NETPLAY_DUAL_INSTANCE=1 platform=$$bp -j4 && \
				cp $(GAMBATTE_DUAL_SRC)/gambatte_libretro.so dist/cores-experimental/$$p/gambatte_dual_libretro.so" || exit 1; \
	done
	@for p in $(PLATFORMS); do \
		printf "   %-7s %s\n" "$$p" \
			"$$(strings -n 6 dist/cores-experimental/$$p/gambatte_dual_libretro.so | grep -m1 '^v0\.5\.0-netdual')"; \
	done

# The platforms Netplay ships MGBA.pak for. cores/build-mgba.sh also knows
# tg5050 and my355 (NextUI 6.15.0's flags), so adding them here is all it takes.
MGBA_PLATFORMS := tg5040 tg5050 my355 h700 my282

cores-mgba: $(MGBA_STAMP)
	@bad=""; for p in $(PLATFORMS); do \
		case " $(MGBA_PLATFORMS) " in *" $$p "*) ;; *) bad="$$bad $$p" ;; esac; \
	done; \
	if [ -n "$$bad" ]; then \
		echo "cores-mgba: no mGBA platform branch for:$$bad"; \
		echo "  supported: $(MGBA_PLATFORMS)  (override with PLATFORMS=)"; \
		exit 1; \
	fi
	@for p in $(PLATFORMS); do \
		echo "== mgba $$p"; \
		$(MAKE) -s -C "$(BUILDER)" build PLATFORM=$$p PROJECT="$$PWD" \
			CMD="sh cores/build-mgba.sh $$p $(MGBA_SRC) dist/cores/$$p/mgba_libretro.so" || exit 1; \
	done

cores-mgba-dual: $(MGBA_STAMP)
	@bad=""; for p in $(PLATFORMS); do \
		case " $(MGBA_PLATFORMS) " in *" $$p "*) ;; *) bad="$$bad $$p" ;; esac; \
	done; \
	if [ -n "$$bad" ]; then \
		echo "cores-mgba-dual: no mGBA platform branch for:$$bad"; \
		echo "  supported: $(MGBA_PLATFORMS)  (override with PLATFORMS=)"; \
		exit 1; \
	fi
	@for p in $(PLATFORMS); do \
		echo "== mgba-dual $$p"; \
		$(MAKE) -s -C "$(BUILDER)" build PLATFORM=$$p PROJECT="$$PWD" \
			CMD="sh cores/build-mgba.sh $$p $(MGBA_SRC) dist/cores-experimental/$$p/mgba_dual_libretro.so dual" || exit 1; \
	done
	@for p in $(PLATFORMS); do \
		printf "   %-7s abi=%s scheduler=%s\n" "$$p" \
			"$$(nm -D --defined-only dist/cores-experimental/$$p/mgba_dual_libretro.so 2>/dev/null | grep -c retro_dual_get_abi_version)" \
			"$$(strings dist/cores-experimental/$$p/mgba_dual_libretro.so | grep -c 0.11-1-netdual2)"; \
	done
	@for p in $(PLATFORMS); do \
		printf "   %-7s lockstep symbols: gb=%s gba=%s\n" "$$p" \
			"$$(nm --defined-only dist/cores-experimental/$$p/mgba_dual_libretro.so 2>/dev/null | grep -c 'GBSIOLockstep')" \
			"$$(nm --defined-only dist/cores-experimental/$$p/mgba_dual_libretro.so 2>/dev/null | grep -c 'GBASIOLockstep')"; \
	done

test-gambatte-dual: $(GAMBATTE_DUAL_STAMP)
	@test -n "$(ROM_A)" -a -n "$(ROM_B)" || { \
		echo "usage: make test-gambatte-dual ROM_A=/path/a.gb ROM_B=/path/b.gb"; exit 2; }
	@$(MAKE) -s -C "$(GAMBATTE_DUAL_SRC)" test-dual-contract ROM_A="$(abspath $(ROM_A))" ROM_B="$(abspath $(ROM_B))"

# Standalone A30 feasibility package. The archive expands directly into the SD
# card root and is deliberately separate from every Netplay release artifact.
GBLC_STAGE := dist/gblc-my282
GBLC_ARCHIVE := dist/GBLC-my282.pak.zip

gblc-pak: $(GAMBATTE_DUAL_STAMP)
	@$(MAKE) -s -C "$(BUILDER)" build PLATFORM=my282 PROJECT="$$PWD" \
		CMD="make -C $(GAMBATTE_DUAL_SRC) -f Makefile.libretro HAVE_NETWORK=1 NETPLAY_DUAL_INSTANCE=1 platform=my282 clean >/dev/null 2>&1 && \
			make -C $(GAMBATTE_DUAL_SRC) -f Makefile.libretro HAVE_NETWORK=1 NETPLAY_DUAL_INSTANCE=1 platform=my282 -j4"
	@rm -rf "$(GBLC_STAGE)"
	@mkdir -p "$(GBLC_STAGE)/Emus/my282/GBLC.pak" \
		"$(GBLC_STAGE)/Roms/Game Boy Link Cable (GBLC)"
	@cp testing/GBLC.pak/launch.sh testing/GBLC.pak/default.cfg \
		testing/GBLC.pak/README.txt "$(GBLC_STAGE)/Emus/my282/GBLC.pak/"
	@cp "$(GAMBATTE_DUAL_SRC)/gambatte_libretro.so" \
		"$(GBLC_STAGE)/Emus/my282/GBLC.pak/gambatte_dual_libretro.so"
	@cp testing/roms/README.txt "$(GBLC_STAGE)/Roms/Game Boy Link Cable (GBLC)/"
	@chmod +x "$(GBLC_STAGE)/Emus/my282/GBLC.pak/launch.sh"
	@rm -f "$(GBLC_ARCHIVE)"
	@cd "$(GBLC_STAGE)" && zip -qr "$(abspath $(GBLC_ARCHIVE))" Emus Roms
	@echo "built $(GBLC_ARCHIVE)"

# Standalone A30 DraStic package. The open compatibility layer comes from the
# current MyMinUI A30 release; DraStic itself comes from the user's local
# steward-fu/nds checkout because it is proprietary and is not committed here.
NDS_STAGE := dist/nds-my282
NDS_ARCHIVE := dist/NDS-my282.pak.zip
NDS_RUNTIME_NAME := MyMinUI-20260805b-0-my282.zip
NDS_RUNTIME_ZIP ?= .cache/nds/$(NDS_RUNTIME_NAME)
NDS_RUNTIME_URL := https://github.com/Turro75/MyMinUI/releases/download/MyMinUI-20260805/$(NDS_RUNTIME_NAME)
NDS_RUNTIME_SHA256 := 98976677bd425596e9a441e8ccc3f135eb476de5f165c3a2ee43cb468d2cff23
NDS_SOURCE ?= $(abspath $(shell git rev-parse --path-format=absolute --git-common-dir)/../../../cores/nds)

$(NDS_RUNTIME_ZIP):
	@mkdir -p "$(dir $@)"
	@curl -fL "$(NDS_RUNTIME_URL)" -o "$@.tmp"
	@printf '%s  %s\n' "$(NDS_RUNTIME_SHA256)" "$@.tmp" | sha256sum -c -
	@mv "$@.tmp" "$@"

nds-pak: $(NDS_RUNTIME_ZIP)
	@test -f "$(NDS_SOURCE)/drastic/drastic32" || { \
		echo "missing $(NDS_SOURCE)/drastic/drastic32" >&2; \
		echo "set NDS_SOURCE=/path/to/steward-fu/nds" >&2; exit 1; }
	@printf '%s  %s\n' "$(NDS_RUNTIME_SHA256)" "$(NDS_RUNTIME_ZIP)" | sha256sum -c -
	@rm -rf "$(NDS_STAGE)" "$(NDS_ARCHIVE)"
	@mkdir -p "$(NDS_STAGE)/Emus/my282/NDS.pak" \
		"$(NDS_STAGE)/Roms/Nintendo DS (NDS)"
	@unzip -q "$(NDS_RUNTIME_ZIP)" 'Emus/my282/NDS.pak/drastic/*' -d "$(NDS_STAGE)/runtime"
	@cp -a "$(NDS_STAGE)/runtime/Emus/my282/NDS.pak/drastic" \
		"$(NDS_STAGE)/Emus/my282/NDS.pak/"
	@rm -rf "$(NDS_STAGE)/runtime"
	@cp "$(NDS_SOURCE)/drastic/drastic32" \
		"$(NDS_STAGE)/Emus/my282/NDS.pak/drastic/drastic"
	@base64 -d testing/NDS.pak/nds.cfg.b64 \
		> "$(NDS_STAGE)/Emus/my282/NDS.pak/drastic/res/nds.cfg"
	@cp testing/NDS.pak/launch.sh testing/NDS.pak/hard-quit.sh \
		testing/NDS.pak/README.txt \
		"$(NDS_STAGE)/Emus/my282/NDS.pak/"
	@cp testing/roms/NDS-README.txt "$(NDS_STAGE)/Roms/Nintendo DS (NDS)/README.txt"
	@chmod 755 "$(NDS_STAGE)/Emus/my282/NDS.pak/launch.sh" \
		"$(NDS_STAGE)/Emus/my282/NDS.pak/hard-quit.sh" \
		"$(NDS_STAGE)/Emus/my282/NDS.pak/drastic/drastic"
	@cd "$(NDS_STAGE)" && zip -qr "$(abspath $(NDS_ARCHIVE))" Emus Roms
	@echo "built $(NDS_ARCHIVE)"

# First multiplayer milestones: architecture-specific Wi-Fi MMIO hooks plus an
# opt-in, independently owned state model. Passthrough remains the default until
# IRQ, emulated-time and radio behavior are implemented and device-tested.
NDS_WIFI_A30_ARCHIVE := dist/NDS-WiFi-a30.pak.zip
NDS_BRICK_SOURCE ?= $(abspath $(shell git rev-parse --path-format=absolute --git-common-dir)/../../../cores/minui-nintendo-ds-pak)

nds-wifi-hooks:
	@docker run --rm -u $$(id -u):$$(id -g) -v "$(CURDIR):/src" -w /src/cores/drastic-wifi \
		nextui-my282-toolchain:local make BUILD=build-a30 \
		CC=arm-a30-linux-gnueabihf-gcc \
		CFLAGS='-O2 -g -march=armv7-a -mfpu=neon -mfloat-abi=hard' build-a30/libdrastic_wifi_diag.so
	@$(MAKE) --no-print-directory drastic-radio

# The radio for DraStic 2.5.2.0 (AArch64): one library serves every platform
# that runs that build.
DRASTIC_RADIO := cores/drastic-wifi/build-brick/libdrastic_wifi.so
TG5040_TOOLCHAIN := ghcr.io/loveretro/tg5040-toolchain@sha256:f131c6af64029a8723d0ce8d3c2682642f5f091b04714f6beedda9bec18477ab

$(DRASTIC_RADIO):
	@$(MAKE) --no-print-directory drastic-radio

drastic-radio:
	@docker run --rm -u $$(id -u):$$(id -g) -v "$(CURDIR):/src" -w /src/cores/drastic-wifi \
		$(TG5040_TOOLCHAIN) make -s BUILD=build-brick \
		CC=/opt/aarch64-nextui-linux-gnu/bin/aarch64-nextui-linux-gnu-gcc \
		CXX=/opt/aarch64-nextui-linux-gnu/bin/aarch64-nextui-linux-gnu-g++ \
		CFLAGS='-O2 -g -march=armv8-a' CXXFLAGS='-O2 -g -march=armv8-a' \
		build-brick/libdrastic_wifi.so
	@docker run --rm -u $$(id -u):$$(id -g) -v "$(CURDIR):/src" -w /src/cores/drastic-wifi \
		$(TG5040_TOOLCHAIN) /opt/aarch64-nextui-linux-gnu/bin/aarch64-nextui-linux-gnu-strip \
		--strip-unneeded -o build-brick/libdrastic_wifi.stripped.so build-brick/libdrastic_wifi.so

# The radio for DraStic 2.5.0.4 (ARMv7): Onion's DraStic on the Miyoo Mini
# family, spruce's DraStic-Steward and drastic32.
DRASTIC_RADIO32 := cores/drastic-wifi/build-armv7/libdrastic_wifi.stripped.so
drastic-radio-armv7:
	@$(MAKE) -s -C "$(BUILDER)" build PLATFORM=my282 PROJECT="$$PWD" \
		CMD="sh cores/drastic-wifi/build-armv7.sh"
	@ls -la $(DRASTIC_RADIO32) | awk '{printf "   %-46s %s bytes\n", $$NF, $$5}'

nds-wifi-a30-pak: nds-pak nds-wifi-hooks
	@cp cores/drastic-wifi/build-a30/libdrastic_wifi_diag.so \
		"$(NDS_STAGE)/Emus/my282/NDS.pak/drastic/libdrastic_wifi.so"
	@cp testing/NDS.pak/WIFI-README.txt \
		"$(NDS_STAGE)/Emus/my282/NDS.pak/"
	@rm -f "$(NDS_WIFI_A30_ARCHIVE)"
	@cd "$(NDS_STAGE)" && zip -qr "$(abspath $(NDS_WIFI_A30_ARCHIVE))" Emus Roms
	@echo "built $(NDS_WIFI_A30_ARCHIVE)"

nds-wifi-paks: nds-wifi-a30-pak

# BusyBox udhcpd for the platforms whose firmware has no DHCP server but can
# serve an ad hoc network (the H700 runs its AP through wpa_supplicant). One
# applet, built in the pinned toolchain image (the H700 shares tg5040's
# compiler and sysroot); the tarball is checked against its published SHA-256.
BUSYBOX_VERSION  := 1.36.1
BUSYBOX_SHA256   := b8cc24c9574d809e7279c3be349795c5d5ceb6fdf19ca709f80cde50e47de314
BUSYBOX_TARBALL  := $(CORE_SRC_ROOT)/busybox-$(BUSYBOX_VERSION).tar.bz2
UDHCPD_PLATFORMS := h700

$(BUSYBOX_TARBALL):
	@mkdir -p "$(CORE_SRC_ROOT)"
	curl -fsSL -o "$@.part" "https://busybox.net/downloads/busybox-$(BUSYBOX_VERSION).tar.bz2"
	echo "$(BUSYBOX_SHA256)  $@.part" | sha256sum -c - >/dev/null
	mv "$@.part" "$@"

# The toolchain image has no bzip2, so the container gets a plain tar.
$(BUSYBOX_TARBALL:.bz2=): $(BUSYBOX_TARBALL)
	bzip2 -dkc "$<" > "$@"

udhcpd: $(BUSYBOX_TARBALL:.bz2=)
	@for p in $(UDHCPD_PLATFORMS); do \
		mkdir -p bin/$$p; \
		docker run --rm -u $$(id -u):$$(id -g) -v "$(CURDIR):/src" -w /src \
			$(TG5040_TOOLCHAIN) sh cores/build-udhcpd.sh "$(BUSYBOX_TARBALL:.bz2=)" bin/$$p/udhcpd || exit 1; \
		printf "   %-7s %s\n" "$$p" "$$(du -h bin/$$p/udhcpd | cut -f1)"; \
	done

check-udhcpd:
	@for p in $(UDHCPD_PLATFORMS); do \
		test -x "bin/$$p/udhcpd" || { echo "missing bin/$$p/udhcpd - run 'make udhcpd' first"; exit 1; }; \
	done

# Stage and package the measurement pak for one platform, laid out as it sits on
# the card so the zip is self-describing: unpack it at the SD root and the pak
# and its ROM folder land where they belong. Same shape as gblc-pak.
#
#   make mgba-pak MGBA_PAK_PLATFORM=tg5040   -> dist/MGBA-tg5040.pak.zip
#   make mgba-pak MGBA_PAK_PLATFORM=my282    -> dist/MGBA-my282.pak.zip
MGBA_PAK_PLATFORM ?= tg5040
MGBA_PAK_STAGE   := dist/mgba-$(MGBA_PAK_PLATFORM)
MGBA_PAK_ARCHIVE := dist/MGBA-$(MGBA_PAK_PLATFORM).pak.zip
MGBA_PAK_DIR     := $(MGBA_PAK_STAGE)/Emus/$(MGBA_PAK_PLATFORM)/MGBA.pak
MGBA_ROM_DIR     := $(MGBA_PAK_STAGE)/Roms/Game Boy Advance (MGBA)

mgba-pak:
	@$(MAKE) --no-print-directory cores-mgba PLATFORMS=$(MGBA_PAK_PLATFORM)
	@rm -rf "$(MGBA_PAK_STAGE)"
	@mkdir -p "$(MGBA_PAK_DIR)" "$(MGBA_ROM_DIR)"
	@cp testing/MGBA.pak/launch.sh testing/MGBA.pak/default.cfg \
		testing/MGBA.pak/README.txt "$(MGBA_PAK_DIR)/"
	@cp dist/cores/$(MGBA_PAK_PLATFORM)/mgba_libretro.so "$(MGBA_PAK_DIR)/"
	@cp testing/roms/README-mgba.txt "$(MGBA_ROM_DIR)/README.txt"
	@chmod +x "$(MGBA_PAK_DIR)"/*.sh
	@rm -f "$(MGBA_PAK_ARCHIVE)"
	@cd "$(MGBA_PAK_STAGE)" && zip -qr "$(abspath $(MGBA_PAK_ARCHIVE))" Emus Roms
	@echo "built $(MGBA_PAK_ARCHIVE)"

cores-gpsp:
	@test -d "$(GPSP_SRC)" || { echo "missing $(GPSP_SRC)"; exit 1; }
	$(call core_build,gpsp,$(GPSP_SRC),)
	@for p in $(PLATFORMS); do \
		printf "   %s: rfu queue depth " "$$p"; \
		grep -c RFU_PKT_QUEUE_SIZE $(GPSP_SRC)/rfu.c; \
	done

COMPAT_CORES := fceumm picodrive snes9x mednafen_supafaust pcsx_rearmed gambatte gpsp \
                race_dual mednafen_wswan_dual

compatibility: compatibility-sources cores compatibility-armv7 compatibility-aarch64 compatibility-link

# The Neo Geo Pocket and WonderSwan link cores (RACE dual, Beetle WonderSwan
# Dual) ship in the compatibility set, not in the pak: copied in from their
# own pinned builds, both word sizes, and into spruce's 32-bit set when it has
# been built. The app finds them in either place (engine_local_core).
compatibility-link: cores-race cores-wswan-dual
	@mkdir -p dist/compatibility/armv7 dist/compatibility/aarch64
	@cp $(RACE_DUAL_CORE) $(WSWAN_DUAL_CORE) dist/compatibility/aarch64/
	@cp $(RACE_DUAL_CORE32) $(WSWAN_DUAL_CORE32) dist/compatibility/armv7/
	@if [ -d dist/compatibility-spruce32/armv7 ]; then \
		cp $(RACE_DUAL_CORE32) $(WSWAN_DUAL_CORE32) dist/compatibility-spruce32/armv7/; \
	fi

compatibility-armv7:
	@$(MAKE) -s -C "$(BUILDER)" build PLATFORM=my282 PROJECT="$$PWD" \
		CMD='COMPAT_START=$(COMPAT_START) sh cores/build-compat.sh armv7'

compatibility-aarch64:
	@$(MAKE) -s -C "$(BUILDER)" build PLATFORM=tg5040 PROJECT="$$PWD" \
		CMD='COMPAT_START=$(COMPAT_START) sh cores/build-compat.sh aarch64'

# The armv7 set matching spruce's 32-bit RetroArch (RetroArch/.retroarch/cores),
# shipped by dist-spruce. Needs dist/cores/my282 (make cores) for gambatte/gpsp.
compatibility-spruce32: compatibility-spruce32-sources
	@$(MAKE) -s -C "$(BUILDER)" build PLATFORM=my282 PROJECT="$$PWD" \
		CMD='COMPAT_START=$(COMPAT_START) sh cores/build-compat.sh armv7 spruce32'

check-compatibility:
	@for arch in armv7 aarch64; do for c in $(COMPAT_CORES); do \
		test -f dist/compatibility/$$arch/$${c}_libretro.so || { \
			echo "missing compatibility $$arch/$$c - run 'make compatibility' first"; exit 1; }; \
	done; done

# The UI needs GFX_/PAD_ from NextUI's common/api.c, which is compiled into
# minarch and unreachable from the shim - so the app carries its own copy.
NEXTUI ?= ../../NextUI

# NEXTUI=/opt/nextui-src is where build-platforms mounts the pinned tree for the
# platform being built - not a path on this machine.
# DSperate (DSP.pak) - a standalone NDS emulator, not a libretro core. Its own
# build lives in cores/dsperate/ (toolchain images, patches, launcher); this stages
# one DSP.pak per platform, holding only that platform's binaries, the way
# MGBA.pak is shipped. launcher/nextui/pak-manage.sh installs it on request.
DSP_PLATFORMS := tg5040 tg5050 h700
DSP_STAGE     := dist/dsp
DSPERATE_REPO ?= https://github.com/beebono/DSperate

cores-dsp:
	@for p in $(DSP_PLATFORMS); do \
		echo "== dsp $$p"; \
		$(MAKE) -s -C cores/dsperate dist-$$p DSPERATE_REPO="$(DSPERATE_REPO)" >/dev/null || exit 1; \
		rm -rf "$(DSP_STAGE)/$$p/DSP.pak"; mkdir -p "$(DSP_STAGE)/$$p/DSP.pak"; \
		( cd cores/dsperate/dist/DSP.pak && for f in *; do \
			case " $(DSP_PLATFORMS) " in *" $$f "*) [ "$$f" = "$$p" ] || continue ;; esac; \
			cp -R "$$f" "$(CURDIR)/$(DSP_STAGE)/$$p/DSP.pak/"; \
		done ); \
		printf "   %-7s %s\n" "$$p" "$$(du -sh $(DSP_STAGE)/$$p/DSP.pak | cut -f1)"; \
	done

check-dsp:
	@for p in $(DSP_PLATFORMS); do \
		test -x "$(DSP_STAGE)/$$p/DSP.pak/$$p/dsperate" || { echo "missing DSP.pak $$p - run 'make cores-dsp' first"; exit 1; }; \
	done

# DraStic local wireless - not a pak but an overlay for the user's own NDS.pak
# (launcher/nextui/pak-manage.sh nds): the radio library and a session-aware
# launch.sh, plus the hash of the DraStic build the radio hooks (2.5.2.0, as
# minui-nintendo-ds-pak ships it). DraStic itself is never copied.
NDS_PLATFORMS  := tg5040 tg5050 h700
NDS_OVERLAY    := dist/nds
DRASTIC_SHA256 := 6e11511907f2188863f68434484d8e1fb70c6c4b597512bed02d38f60370ac11
# NDS.pak itself comes from the Pak Store (minui-nintendo-ds-pak) and is not
# shipped. Its release is fetched here only to check that its DraStic is still
# DRASTIC_SHA256 (0.14.1 through 0.15.1 are).
NDS_BASE_URL    := https://github.com/josegonzalez/minui-nintendo-ds-pak/releases/download/0.15.1/NDS.pak.zip
NDS_BASE_ZIP    := .cache/nds/NDS-0.15.1.pak.zip
NDS_BASE_SHA256 := 3d72074a157e992e642014d05e44fa163744b21fc2fbcd784c731c55beb6ab68

$(NDS_BASE_ZIP):
	@mkdir -p $(dir $@)
	@curl -fL "$(NDS_BASE_URL)" -o "$@.tmp"
	@printf '%s  %s\n' "$(NDS_BASE_SHA256)" "$@.tmp" | sha256sum -c -
	@mv "$@.tmp" "$@"

cores-nds: drastic-radio $(NDS_BASE_ZIP)
	@printf '%s  %s\n' "$(NDS_BASE_SHA256)" "$(NDS_BASE_ZIP)" | sha256sum -c - >/dev/null
	@rm -rf "$(NDS_OVERLAY)/base"
	@test "$$(unzip -p "$(NDS_BASE_ZIP)" drastic/drastic | sha256sum | cut -d' ' -f1)" = "$(DRASTIC_SHA256)" || { \
		echo "NDS.pak release carries a different DraStic" >&2; exit 1; }
	@for p in $(NDS_PLATFORMS); do \
		rm -rf "$(NDS_OVERLAY)/$$p"; \
		mkdir -p "$(NDS_OVERLAY)/$$p/NDS.pak/drastic/libs"; \
		cp $(DRASTIC_RADIO:.so=.stripped.so) "$(NDS_OVERLAY)/$$p/NDS.pak/drastic/libs/libdrastic_wifi.so"; \
		cp cores/drastic-wifi/pak/launch.sh "$(NDS_OVERLAY)/$$p/NDS.pak/"; \
		chmod 755 "$(NDS_OVERLAY)/$$p/NDS.pak/launch.sh"; \
		echo "$(DRASTIC_SHA256)" > "$(NDS_OVERLAY)/$$p/drastic.sha256"; \
		printf "   %-7s %s\n" "$$p" "$$(du -sh $(NDS_OVERLAY)/$$p | cut -f1)"; \
	done

check-nds:
	@for p in $(NDS_PLATFORMS); do \
		test -f "$(NDS_OVERLAY)/$$p/NDS.pak/drastic/libs/libdrastic_wifi.so" || { echo "missing NDS overlay $$p - run 'make cores-nds' first"; exit 1; }; \
	done

app: stamp-commit
	@for p in $(PLATFORMS); do \
		echo "== app $$p"; \
		$(MAKE) -s -C "$(BUILDER)" build PLATFORM=$$p PROJECT="$$PWD" \
			CMD='sh -c "cd app && make PLATFORM='$$p' NEXTUI=/opt/nextui-src"' || exit 1; \
	done
	@ls -la bin/*/netplay.elf bin/*/netplay-broker.elf bin/*/netplay-wifips.elf bin/*/netplay-quickmenu.elf | awk '{printf "   %-46s %s bytes\n", $$NF, $$5}'

# testing/corecmp: the per-frame trace harness for comparing two builds of a
# core (usage at the top of testing/corecmp/corecmp.c and run-pair.sh).
corecmp:
	@for p in tg5040 h700; do \
		$(MAKE) -s -C "$(BUILDER)" build PLATFORM=$$p PROJECT="$$PWD" \
			CMD='sh -c "cd testing/corecmp && make PLATFORM='$$p'"' || exit 1; \
	done

###########################################################
# spruce: the same app, shim and cores as App/Netplay.
#
# PyUI draws the whole app, invitations included. netplay.elf on spruce is
# the headless engine behind it (app/spruce/engine.c): session control only,
# linking libc and libdl, so nothing from NextUI's runtime is packaged.
###########################################################

SPRUCE_PLATFORMS := tg5040 tg5050 my355 h700 my282 my285
# The Miyoo Mini Flip (spruce's MiyooMini, NextUI's my285) is built with the
# A30's toolchain and SDK - NextUI's own my285 image is that toolchain - and
# runs the A30's shim and packaged cores; only its app binaries are its own.
SPRUCE_STAGE     := dist/stage-spruce
# The my355 build (the Flip and every dArkMoss device) is compiled with the
# H700 toolchain, the build those bases have run so far; PLATFORM at runtime
# still selects my355's cores, state and Wi-Fi profile.
app-spruce: stamp-commit
	@for p in $(SPRUCE_PLATFORMS); do \
		echo "== app spruce $$p"; \
		sdk=$$p; [ "$$p" != my355 ] || sdk=h700; [ "$$p" != my285 ] || sdk=my282; \
		$(MAKE) -s -C "$(BUILDER)" build PLATFORM=$$sdk PROJECT="$$PWD" \
			CMD='sh -c "cd app && make PLATFORM='$$sdk' SPRUCE_RUNTIME_PLATFORM='$$p' FIRMWARE=spruce NEXTUI=/opt/nextui-src"' || exit 1; \
	done
	@ls -la bin/spruce/*/netplay*.elf | awk '{printf "   %-46s %s bytes\n", $$NF, $$5}'

dist-spruce: $(foreach p,$(SPRUCE_PLATFORMS),check-shim-$(if $(filter my285,$(p)),my282,$(p)) check-spruce-app-$(p)) check-spruce-cable-tg5040 check-netplay-cores check-udhcpd check-compatibility \
             $(DRASTIC_RADIO)
	@rm -rf "$(SPRUCE_STAGE)" "$(SPRUCE_ARCHIVE)"
	@D="$(SPRUCE_STAGE)/App/$(SPRUCE_APP_DIR)"; \
	launcher/flatten.sh spruce "$$D/launcher" && \
	mv "$$D/launcher/launch.sh" "$$D/launcher/config.json" "$$D/" && \
	if [ "$(BETA)" = "1" ]; then \
		sed -i 's/"label":[[:space:]]*"Netplay"/"label": "Netplay Beta"/' "$$D/config.json"; \
	fi && \
	mv "$$D/launcher/session.conf.example" "$$D/launcher/pak_hints.json" \
	   "$$D/launcher/pak_onboarding.json" "$$D/" && \
	cp README.md "$$D/" && \
	if [ -d res/onboarding ]; then mkdir -p "$$D/res" && cp -R res/onboarding "$$D/res/"; fi && \
	mkdir -p "$$D/cores/retroarch-options" && \
	cp -R cores/retroarch-options/spruce "$$D/cores/retroarch-options/" && \
	cp res/spruce-netplay.png "$$D/netplay.png" && \
	mkdir -p "$$D/spruce_ui" && cp app/spruce/*.py app/spruce/CHEEVOS-LICENSE "$$D/spruce_ui/" && \
	for p in $(SPRUCE_PLATFORMS); do \
		mkdir -p "$$D/bin/$$p" && \
		cp bin/spruce/$$p/netplay.elf bin/spruce/$$p/netplay-broker.elf \
		   bin/spruce/$$p/netplay-wifips.elf "$$D/bin/$$p/" && \
		if [ "$$p" = my285 ]; then continue; fi; \
		mkdir -p "$$D/cores/override/$$p" && \
		cp bin/$$p/netplay_shim.so "$$D/bin/$$p/" && \
		if [ "$$p" != my282 ]; then \
			_radio="$(DRASTIC_RADIO:.so=.stripped.so)"; [ -f "$$_radio" ] || _radio="$(DRASTIC_RADIO)"; \
			cp "$$_radio" "$$D/bin/$$p/libdrastic_wifi.so" || exit 1; \
		fi && \
		cp dist/cores/$$p/gambatte_libretro.so dist/cores/$$p/gpsp_libretro.so \
		   dist/cores-experimental/$$p/gambatte_dual_libretro.so "$$D/cores/override/$$p/" || exit 1; \
		case $$p in my282) gs=$(GEARSYSTEM_LINK_CORE32) tg=$(TGBDUAL_CORE32) gp=$(GPSP_PLUS_CORE32) sw="$(SUPERWHIZKID_CORE32) $(SUPERWHIZKID_DUAL_CORE32)" ;; *) gs=$(GEARSYSTEM_LINK_CORE) tg=$(TGBDUAL_CORE) gp=$(GPSP_PLUS_CORE) sw="$(SUPERWHIZKID_CORE) $(SUPERWHIZKID_DUAL_CORE)" ;; esac; \
		cp $$gs $$gp $$sw "$$D/cores/override/$$p/" || exit 1; \
		if [ -f "$$tg" ]; then cp "$$tg" "$$D/cores/override/$$p/"; else echo "   (no $$tg: no TGB Dual engine)"; fi; \
		case " $(MGBA_PLATFORMS) " in *" $$p "*) \
			cp dist/cores-experimental/$$p/mgba_dual_libretro.so "$$D/cores/override/$$p/" || exit 1 ;; \
		esac; \
		case " $(UDHCPD_PLATFORMS) " in *" $$p "*) \
			cp bin/$$p/udhcpd "$$D/bin/$$p/" || exit 1 ;; \
		esac; \
	done && \
	cp bin/spruce/tg5040/netplay-cable.elf "$$D/bin/tg5040/" && \
	cp bin/spruce/h700/netplay-cable.elf "$$D/bin/h700/" && \
	if [ -d dist/compatibility/aarch64 ]; then \
		mkdir -p "$$D/cores/compatibility" && \
		cp -R dist/compatibility/aarch64 "$$D/cores/compatibility/" && \
		cp cores/compatibility-platforms.txt "$$D/cores/compatibility/PLATFORMS.txt"; \
	fi && \
	if [ -d dist/compatibility-spruce32/armv7 ]; then \
		mkdir -p "$$D/cores/compatibility" && \
		cp -R dist/compatibility-spruce32/armv7 "$$D/cores/compatibility/"; \
	fi && \
	chmod 755 "$$D/launch.sh" "$$D/launcher"/* && find "$$D/bin" -type f -exec chmod 755 {} +
	@cd "$(SPRUCE_STAGE)" && zip -q -r "$(abspath $(SPRUCE_ARCHIVE))" App -x '*/.DS_Store'
	@du -h "$(SPRUCE_ARCHIVE)"

check-spruce-app-%:
	@test -f bin/spruce/$*/netplay.elf || { \
		echo "missing bin/spruce/$*/netplay.elf - run 'make app-spruce' first"; exit 1; }

###########################################################
# Onion (RedOnion and upstream Onion): App/Netplay on the Mini Plus and Mini
# Flip, the two Wi-Fi members of the Miyoo Mini family.
#
# netplay.elf is spruce's headless engine built with Onion's checks and
# launcher (FIRMWARE=onion, the A30's toolchain as for spruce's Mini Flip). The
# menus are netplay-ui (app/onion), drawn with Miyoo-UI against Onion's SDL
# 1.2 in the Miyoo Mini toolchain. Shim and cores are the A30's (armv7).
#
# Onion's own RetroArch cores are its own revisions (FCEUmm f52037a in
# RedOnion 4.5.1), which no peer runs, so a session almost always plays on the
# packaged compatibility cores. Those are the shared-revision armv7 set
# (dist/compatibility/armv7, the same revisions as the aarch64 set), not the
# spruce32 set: negotiation compares this armv7 build with a 64-bit peer's
# aarch64 one, and only the shared revisions can match.
###########################################################

ONION_STAGE   := dist/stage-onion
ONION_OVERRIDE_CORES := $(addprefix dist/cores/my282/,$(addsuffix _libretro.so,gambatte gpsp mgba)) \
                       $(addprefix dist/cores-experimental/my282/,$(addsuffix _libretro.so,gambatte_dual mgba_dual)) \
                       $(GEARSYSTEM_LINK_CORE32) $(TGBDUAL_CORE32) $(GPSP_PLUS_CORE32) $(SUPERWHIZKID_CORE32) $(SUPERWHIZKID_DUAL_CORE32)
ONION_COMPAT_CORES := $(addprefix dist/compatibility/armv7/,$(addsuffix _libretro.so,$(COMPAT_CORES)))
# The Miyoo-UI checkout (widgets branch); app/onion finds one beside my-paks
# when this is empty.
MUI_DIR ?=

app-onion: stamp-commit
	@echo "== app onion my285 (engine)"
	@$(MAKE) -s -C "$(BUILDER)" build PLATFORM=my282 PROJECT="$$PWD" \
		CMD='sh -c "cd app && make PLATFORM=my282 SPRUCE_RUNTIME_PLATFORM=my285 FIRMWARE=onion NEXTUI=/opt/nextui-src"'
	@echo "== app onion my285 (netplay-ui)"
	@$(MAKE) -s -C app/onion $(if $(MUI_DIR),MUI_DIR=$(MUI_DIR))
	@ls -la bin/onion/my285/ | awk 'NR > 3 {printf "   %-46s %s bytes\n", "bin/onion/my285/" $$NF, $$5}'

# muOS (Andromeda): Netplay's NextUI front end built for muOS (FIRMWARE=muos:
# app/muos stages NextUI's platform layer with muOS's pad codes and stubs
# libmsettings) for each muOS platform, with that platform's toolchain, beside
# the platform's own shim. It answers --ctl headless as well
# (docs/muos-port-plan.md).
MUOS_PLATFORMS ?= h700 tg5040
app-muos: stamp-commit
	@for p in $(MUOS_PLATFORMS); do \
		echo "== app muos $$p"; \
		$(MAKE) -s -C "$(BUILDER)" build PLATFORM=$$p PROJECT="$$PWD" \
			CMD='sh -c "cd app && make PLATFORM='$$p' FIRMWARE=muos NEXTUI=/opt/nextui-src && mkdir -p ../bin/muos/res && cp /opt/nextui-src/skeleton/SYSTEM/res/assets@2x.png /opt/nextui-src/skeleton/SYSTEM/res/inputs@2x.png /opt/nextui-src/skeleton/SYSTEM/res/*.ttf /opt/nextui-src/skeleton/SYSTEM/res/*.otf ../bin/muos/res/"' || exit 1; \
		ls -la bin/muos/$$p/ | awk 'NR > 3 {printf "   %-46s %s bytes\n", "bin/muos/'$$p'/" $$NF, $$5}'; \
	done
	@#  bin/muos/res: NextUI's art and fonts at the scale the H700 and TrimUI
	@#  builds draw at (2), from the pinned NextUI tree; dist-muos ships them.

# MUOS/application/Netplay (or Netplay-Beta) as a .muxapp, which muOS's Archive
# Manager unzips over the installed copy (unzip -o: files replaced, nothing
# deleted). The shim and front end are required for every MUOS_PLATFORMS; the
# link and paired cores and the compatibility set go in when they are built,
# and are named when they are not.
MUOS_STAGE   := dist/stage-muos
MUOS_ARCHIVE := dist/muOS-$(subst .pak,,$(PAK)).muxapp
MUOS_APP_DIR := $(subst .pak,,$(PAK))
dist-muos: $(foreach p,$(MUOS_PLATFORMS),check-shim-$(p)) check-muos-app
	@rm -rf "$(MUOS_STAGE)" "$(MUOS_ARCHIVE)"
	@D="$(MUOS_STAGE)/$(MUOS_APP_DIR)"; mkdir -p "$$D/backup" && \
	launcher/flatten.sh muos "$$D/launcher" && \
	mv "$$D/launcher/mux_launch.sh" "$$D/" && \
	if [ "$(BETA)" = "1" ]; then \
		sed -i 's/^# GRID: Netplay$$/# GRID: Netplay Beta/' "$$D/mux_launch.sh"; \
	fi && \
	mv "$$D/launcher/session.conf.example" "$$D/launcher/pak_hints.json" \
	   "$$D/launcher/pak_onboarding.json" "$$D/" && \
	cp README.md "$$D/" && \
	git rev-parse HEAD > "$$D/SOURCE_COMMIT" && \
	mkdir -p "$$D/res/nextui" && cp bin/muos/res/* "$$D/res/nextui/" && \
	if [ -d res/onboarding ]; then cp -R res/onboarding "$$D/res/"; fi && \
	mkdir -p "$$D/cores/retroarch-options" && \
	cp -R cores/retroarch-options/spruce "$$D/cores/retroarch-options/" && \
	for p in $(MUOS_PLATFORMS); do \
		mkdir -p "$$D/bin/$$p" "$$D/cores/override/$$p" && \
		cp bin/muos/$$p/netplay.elf bin/muos/$$p/netplay-broker.elf \
		   bin/muos/$$p/netplay-wifips.elf bin/muos/$$p/netplay-cable.elf \
		   bin/$$p/netplay_shim.so "$$D/bin/$$p/" || exit 1; \
		for c in dist/cores/$$p/gambatte_libretro.so dist/cores/$$p/gpsp_libretro.so \
		         dist/cores-experimental/$$p/gambatte_dual_libretro.so \
		         dist/cores-experimental/$$p/mgba_dual_libretro.so \
		         $(GEARSYSTEM_LINK_CORE) $(GPSP_PLUS_CORE) $(TGBDUAL_CORE) \
		         $(SUPERWHIZKID_CORE) $(SUPERWHIZKID_DUAL_CORE); do \
			if [ -f "$$c" ]; then cp "$$c" "$$D/cores/override/$$p/"; \
			else echo "   (no $$c for $$p)"; fi; \
		done; \
	done && \
	if [ -d dist/compatibility/aarch64 ]; then \
		mkdir -p "$$D/cores/compatibility" && \
		cp -R dist/compatibility/aarch64 "$$D/cores/compatibility/" && \
		cp cores/compatibility-platforms.txt "$$D/cores/compatibility/PLATFORMS.txt"; \
	else echo "   (no dist/compatibility/aarch64: no compatibility cores - run 'make compatibility')"; fi && \
	chmod 755 "$$D/mux_launch.sh" "$$D/launcher"/* && find "$$D/bin" -type f -exec chmod 755 {} +
	@cd "$(MUOS_STAGE)" && zip -q -r "$(abspath $(MUOS_ARCHIVE))" "$(MUOS_APP_DIR)" -x '*/.DS_Store'
	@du -h "$(MUOS_ARCHIVE)"

check-muos-app:
	@for p in $(MUOS_PLATFORMS); do for f in netplay.elf netplay-broker.elf netplay-wifips.elf netplay-cable.elf; do \
		test -f bin/muos/$$p/$$f || { echo "missing bin/muos/$$p/$$f - run 'make app-muos' first"; exit 1; }; \
	done; done
	@test -f bin/muos/res/assets@2x.png || { echo "missing bin/muos/res - run 'make app-muos' first"; exit 1; }

dist-onion: check-shim-my282 check-onion-app check-onion-cores
	@rm -rf "$(ONION_STAGE)" "$(ONION_ARCHIVE)"
	@D="$(ONION_STAGE)/App/$(ONION_APP_DIR)"; mkdir -p "$$D/backup" && \
	launcher/flatten.sh onion "$$D/launcher" && \
	mv "$$D/launcher/launch.sh" "$$D/launcher/config.json" "$$D/" && \
	if [ "$(BETA)" = "1" ]; then \
		sed -i 's/"label":[[:space:]]*"Netplay"/"label": "Netplay Beta"/' "$$D/config.json"; \
	fi && \
	mv "$$D/launcher/session.conf.example" "$$D/launcher/pak_hints.json" \
	   "$$D/launcher/pak_onboarding.json" "$$D/" && \
	cp README.md "$$D/" && \
	cp res/spruce-netplay.png "$$D/netplay.png" && \
	mkdir -p "$$D/res" && cp -R app/onion/build/fonts "$$D/res/fonts" && \
	mkdir -p "$$D/cores/retroarch-options" && \
	cp -R cores/retroarch-options/spruce "$$D/cores/retroarch-options/" && \
	mkdir -p "$$D/bin/my285" "$$D/bin/my282" "$$D/cores/override/my282" && \
	cp bin/onion/my285/netplay.elf bin/onion/my285/netplay-broker.elf \
	   bin/onion/my285/netplay-wifips.elf bin/onion/my285/netplay-ui "$$D/bin/my285/" && \
	cp bin/my282/netplay_shim.so "$$D/bin/my282/" && \
	if [ -f $(DRASTIC_RADIO32) ]; then cp $(DRASTIC_RADIO32) "$$D/bin/my282/libdrastic_wifi.so"; \
	else echo "   (no $(DRASTIC_RADIO32): no DS local wireless - run 'make drastic-radio-armv7')"; fi && \
	cp $(ONION_OVERRIDE_CORES) "$$D/cores/override/my282/" && \
	mkdir -p "$$D/cores/compatibility/armv7" && \
	cp $(ONION_COMPAT_CORES) "$$D/cores/compatibility/armv7/" && \
	cp cores/compatibility-platforms.txt "$$D/cores/compatibility/PLATFORMS.txt" && \
	chmod 755 "$$D/launch.sh" "$$D/launcher"/* && find "$$D/bin" -type f -exec chmod 755 {} +
	@cd "$(ONION_STAGE)" && zip -q -r "$(abspath $(ONION_ARCHIVE))" App -x '*/.DS_Store'
	@du -h "$(ONION_ARCHIVE)"

check-onion-cores:
	@for core in $(ONION_OVERRIDE_CORES) $(ONION_COMPAT_CORES); do \
		test -s "$$core" || { echo "missing Onion core $$core - see docs/release.md" >&2; exit 1; }; \
	done

check-onion-app:
	@for f in netplay.elf netplay-broker.elf netplay-wifips.elf netplay-ui; do \
		test -f bin/onion/my285/$$f || { echo "missing bin/onion/my285/$$f - run 'make app-onion' first"; exit 1; }; \
	done
	@test -d app/onion/build/fonts || { echo "missing Miyoo-UI fonts - run 'make app-onion' first"; exit 1; }

test:
	@cc -Wall -I app -o /tmp/netplay-engines-test testing/engines-test.c app/engines.c && /tmp/netplay-engines-test
	@/tmp/netplay-engines-test --matrix | diff -u docs/engine-matrix.md - || { echo "docs/engine-matrix.md is stale: regenerate with --matrix"; exit 1; }
	@./testing/test-cableproto.sh
	@./testing/test-brick-cable.sh
	@sh ./shim/test/regressions.sh
	@sh ./testing/test-compat-deadline.sh
	@sh ./testing/test-rollback-agree.sh
	@sh ./testing/test-multi-guest.sh
	@./testing/test-announce-features.sh
	@./testing/test-whats-new.sh
	@sh ./testing/test-save-backup.sh
	@./shim/test/run.sh
	@./shim/test/link.sh
	@./shim/test/dual.sh
	@./shim/test/retroarch.sh
	@./shim/test/rollback.sh
	@./shim/test/adapt.sh
	@./shim/test/compat.sh
	@./shim/test/romscan.sh
	@./shim/test/pipe.sh
	@./shim/test/session-link.sh
	@./shim/test/multipeer.sh
	@./shim/test/multipeer-edge.sh
	@./shim/test/analog.sh
	@./shim/test/inet.sh
	@./shim/test/turn.sh
	@./shim/test/fuzz.sh
	@./cores/tests/run.sh
	@./cores/tests/mgbalockstep.sh
	@./cores/tests/mgbadual.sh
	@./cores/tests/dualstate.sh
	@sh ./cores/tests/gpspzip.sh
	@./testing/test-mgba-launch.sh
	@./testing/test-mgba-manage.sh
	@./testing/test-dsp-manage.sh
	@./testing/test-dsp-shadow.sh
	@./testing/test-nds-manage.sh
	@./testing/test-hints.sh
	@./testing/test-instanced-ui.sh
	@./testing/test-wifi-platform.sh
	@./testing/test-log-rotation.sh
	@./testing/test-wifi-watchdog.sh
	@./testing/test-status-icon.sh
	@./testing/test-quick-menu.sh
	@./testing/test-varnish-install.sh
	@./launcher/test.sh
	@sh ./launcher/test-muos.sh
	@PYTHONDONTWRITEBYTECODE=1 python3 testing/test-spruce-ui.py
	@PYTHONDONTWRITEBYTECODE=1 python3 testing/test-spruce-targets.py
	@PYTHONDONTWRITEBYTECODE=1 python3 testing/test-hybrid-setting.py
	@PYTHONDONTWRITEBYTECODE=1 python3 tools/test-netplay-harness.py

###########################################################
# Test build.
#
# Built from an allowlist, not by excluding things from the repo. The repo
# carries ~16MB of patched per-NextUI-build binaries, a NextUI source overlay
# and the shim sources, none of which belong on the device - and an exclusion
# list silently ships whatever it forgets.
#
# Note this stages launcher/nextui/pak-launch.sh as launch.sh rather than the pak's own
# launch.sh. Both run bin/$PLATFORM/netplay.elf; pak-launch.sh is the one that
# sets SDCARD_PATH/SYSTEM_PATH/LOGS_PATH explicitly and creates the log dir, so
# it works when the frontend has not exported them.
#
# (An older comment here said netplay.elf was excluded from this build. That
# referred to a different, long-removed netplay.elf which installed patched
# system binaries - the thing the shim architecture replaced. The current app is
# shipped and is the pak's whole UI.)
###########################################################

BASE_DIST_CHECKS := $(foreach p,$(PLATFORMS),check-shim-$(p) check-app-$(p)) $(foreach p,$(filter $(CABLE_PLATFORMS),$(PLATFORMS)),check-cable-$(p)) check-netplay-cores check-dsp check-nds check-varnish check-udhcpd

dist: dist-base dist-compatibility dist-full
	@echo
	@du -h "$(BASE_ARCHIVE)" "$(COMPAT_ARCHIVE)" "$(FULL_ARCHIVE)"

dist-complete: dist-full dist-spruce
	@python3 tools/check-release.py

# One command for a release: refuse uncommitted changes, rebuild Netplay's own
# programs (each carries this commit's stamp), then package and check all three
# zips. Cores are reused: they come from pinned revisions, and dist-complete's
# check-netplay-cores refuses stale ones. Build them first after a pin changes.
release:
	@[ -z "$$(git status --porcelain --untracked-files=no)" ] || { echo "commit first: a release builds from a clean tree"; exit 1; }
	$(MAKE) app app-spruce shim app-onion
	$(MAKE) dist-complete dist-onion
	@cd dist && sha256sum NextUI-Netplay-Complete.zip Spruce-Netplay-Complete.zip Onion-Netplay.zip
.PHONY: release

dist-base: $(BASE_DIST_CHECKS)
	@rm -rf "$(BASE_STAGE)" "$(BASE_ARCHIVE)"
	@mkdir -p "$(BASE_STAGE)/$(PAK)/launcher" "$(BASE_STAGE)/$(PAK)/state" dist

	@cp pak.json README.md "$(BASE_STAGE)/$(PAK)/"
	@if [ "$(BETA)" = "1" ]; then \
		sed -i -e 's/"name":[[:space:]]*"Netplay"/"name": "Netplay Beta"/' \
		       -e 's/"release_filename":[[:space:]]*"NextUI-Netplay-Complete.zip"/"release_filename": "NextUI-Netplay-Beta-Complete.zip"/' \
		       "$(BASE_STAGE)/$(PAK)/pak.json"; \
	fi
	@cp launcher/nextui/pak-launch.sh "$(BASE_STAGE)/$(PAK)/launch.sh"
	@launcher/flatten.sh nextui "$(BASE_STAGE)/$(PAK)/launcher"
	@rm -f "$(BASE_STAGE)/$(PAK)/launcher/pak-launch.sh" "$(BASE_STAGE)/$(PAK)/launcher/session.conf.example"
	@mv "$(BASE_STAGE)/$(PAK)/launcher/pak_hints.json" "$(BASE_STAGE)/$(PAK)/launcher/pak_onboarding.json" \
	    "$(BASE_STAGE)/$(PAK)/"
	@for p in $(VARNISH_PLATFORMS); do \
		mkdir -p "$(BASE_STAGE)/$(PAK)/varnish"; \
		cp -R dist/varnish/$$p "$(BASE_STAGE)/$(PAK)/varnish/$$p"; \
	done
	@mkdir -p "$(BASE_STAGE)/$(PAK)/res"
	@cp res/status@1x.png res/status@2x.png res/status@3x.png res/status@4x.png \
	    "$(BASE_STAGE)/$(PAK)/res/"
	@if [ -d res/onboarding ]; then cp -R res/onboarding "$(BASE_STAGE)/$(PAK)/res/"; fi
	@cp launcher/common/session.conf.example "$(BASE_STAGE)/$(PAK)/"
	@mkdir -p "$(BASE_STAGE)/$(PAK)/cores/override"
	@mkdir -p "$(BASE_STAGE)/$(PAK)/cores/retroarch-options"
	@cp -R cores/retroarch-options/spruce "$(BASE_STAGE)/$(PAK)/cores/retroarch-options/"
	@for p in $(PLATFORMS); do \
		mkdir -p "$(BASE_STAGE)/$(PAK)/cores/override/$$p"; \
		cp dist/cores/$$p/gambatte_libretro.so dist/cores/$$p/gpsp_libretro.so \
		   "$(BASE_STAGE)/$(PAK)/cores/override/$$p/"; \
		cp dist/cores-experimental/$$p/gambatte_dual_libretro.so \
		   "$(BASE_STAGE)/$(PAK)/cores/override/$$p/"; \
		case $$p in my282|my285) gs=$(GEARSYSTEM_LINK_CORE32) tg=$(TGBDUAL_CORE32) gp=$(GPSP_PLUS_CORE32) sw="$(SUPERWHIZKID_CORE32) $(SUPERWHIZKID_DUAL_CORE32)" ;; *) gs=$(GEARSYSTEM_LINK_CORE) tg=$(TGBDUAL_CORE) gp=$(GPSP_PLUS_CORE) sw="$(SUPERWHIZKID_CORE) $(SUPERWHIZKID_DUAL_CORE)" ;; esac; \
		cp $$gs $$gp $$sw "$(BASE_STAGE)/$(PAK)/cores/override/$$p/"; \
		if [ -f "$$tg" ]; then cp "$$tg" "$(BASE_STAGE)/$(PAK)/cores/override/$$p/"; fi; \
	done
	@for p in $(MGBA_PLATFORMS); do \
		mkdir -p "$(BASE_STAGE)/$(PAK)/cores/mgba/$$p/MGBA.pak" \
		             "$(BASE_STAGE)/$(PAK)/cores/override/$$p"; \
		cp testing/MGBA.pak/launch.sh testing/MGBA.pak/default.cfg testing/MGBA.pak/README.txt \
		   "$(BASE_STAGE)/$(PAK)/cores/mgba/$$p/MGBA.pak/"; \
		cp dist/cores/$$p/mgba_libretro.so \
		   "$(BASE_STAGE)/$(PAK)/cores/mgba/$$p/MGBA.pak/"; \
		cp dist/cores-experimental/$$p/mgba_dual_libretro.so \
		   "$(BASE_STAGE)/$(PAK)/cores/override/$$p/"; \
	done
	@for p in $(DSP_PLATFORMS); do \
		case " $(PLATFORMS) " in *" $$p "*) ;; *) continue ;; esac; \
		mkdir -p "$(BASE_STAGE)/$(PAK)/cores/dsp/$$p"; \
		cp -R "$(DSP_STAGE)/$$p/DSP.pak" "$(BASE_STAGE)/$(PAK)/cores/dsp/$$p/"; \
	done
	@for p in $(NDS_PLATFORMS); do \
		case " $(PLATFORMS) " in *" $$p "*) ;; *) continue ;; esac; \
		mkdir -p "$(BASE_STAGE)/$(PAK)/cores/nds"; \
		cp -R "$(NDS_OVERLAY)/$$p" "$(BASE_STAGE)/$(PAK)/cores/nds/"; \
	done
	@for p in $(PLATFORMS); do \
		mkdir -p "$(BASE_STAGE)/$(PAK)/bin/$$p"; \
		cp bin/$$p/netplay_shim.so "$(BASE_STAGE)/$(PAK)/bin/$$p/"; \
		cp bin/$$p/netplay.elf "$(BASE_STAGE)/$(PAK)/bin/$$p/"; \
		cp bin/$$p/netplay-broker.elf "$(BASE_STAGE)/$(PAK)/bin/$$p/"; \
		cp bin/$$p/netplay-wifips.elf "$(BASE_STAGE)/$(PAK)/bin/$$p/"; \
		cp bin/$$p/netplay-quickmenu.elf "$(BASE_STAGE)/$(PAK)/bin/$$p/"; \
		done
	@for p in $(CABLE_PLATFORMS); do \
		case " $(PLATFORMS) " in *" $$p "*) cp bin/$$p/netplay-cable.elf "$(BASE_STAGE)/$(PAK)/bin/$$p/" ;; esac; \
	done
	@for p in $(UDHCPD_PLATFORMS); do \
		cp bin/$$p/udhcpd "$(BASE_STAGE)/$(PAK)/bin/$$p/"; \
	done
	@chmod 755 "$(BASE_STAGE)/$(PAK)/launch.sh" "$(BASE_STAGE)/$(PAK)/launcher"/*
	@find "$(BASE_STAGE)" -name '.DS_Store' -delete
	@cd "$(BASE_STAGE)/$(PAK)" && zip -q -r "$(abspath $(BASE_ARCHIVE))" . -x '.*' '*/.*'

dist-compatibility: check-compatibility
	@rm -rf "$(COMPAT_STAGE)" "$(COMPAT_ARCHIVE)"
	@mkdir -p "$(COMPAT_STAGE)/$(PAK)/cores/compatibility"
	@cp -R dist/compatibility/armv7 dist/compatibility/aarch64 \
		"$(COMPAT_STAGE)/$(PAK)/cores/compatibility/"
	@cp cores/compatibility-platforms.txt "$(COMPAT_STAGE)/$(PAK)/cores/compatibility/PLATFORMS.txt"
	@cd "$(COMPAT_STAGE)/$(PAK)" && zip -q -r "$(abspath $(COMPAT_ARCHIVE))" . -x '.*' '*/.*'

dist-full: dist-base check-compatibility
	@rm -rf "$(FULL_STAGE)" "$(FULL_ARCHIVE)"
	@cp -a "$(BASE_STAGE)" "$(FULL_STAGE)"
	@mkdir -p "$(FULL_STAGE)/$(PAK)/cores/compatibility"
	@cp -R dist/compatibility/armv7 dist/compatibility/aarch64 \
		"$(FULL_STAGE)/$(PAK)/cores/compatibility/"
	@cp cores/compatibility-platforms.txt "$(FULL_STAGE)/$(PAK)/cores/compatibility/PLATFORMS.txt"
	@cd "$(FULL_STAGE)/$(PAK)" && zip -q -r "$(abspath $(FULL_ARCHIVE))" . -x '.*' '*/.*'

check-netplay-cores:
	@for p in $(PLATFORMS); do for c in gambatte gpsp; do \
		test -f dist/cores/$$p/$${c}_libretro.so || { \
			echo "missing netplay core $$p/$$c - run 'make cores' first"; exit 1; }; \
	done; \
	test -f dist/cores-experimental/$$p/gambatte_dual_libretro.so || { \
		echo "missing netplay core $$p/gambatte_dual - run 'make cores' first"; exit 1; }; \
	done
	@# Every platform must carry the pinned link cores: a partial rebuild once
	@# shipped two gambatte and two gpSP builds in one release, so a cross-device
	@# session ran different cores on each end. The hash is the source checkout's
	@# HEAD, so this also catches a cache checkout moved off the pin.
	@g=$$(echo $(GAMBATTE_REV) | cut -c1-7); s=$$(echo $(GPSP_REV) | cut -c1-7); bad=0; \
	chk() { strings -n 6 "$$1" 2>/dev/null | grep -q -- "$$2" || { \
		echo "stale link core $$1: want '$$2', has '$$(strings -n 6 "$$1" 2>/dev/null | grep -m1 -- "$$3")'"; bad=1; }; }; \
	for p in $(PLATFORMS); do \
		chk dist/cores/$$p/gambatte_libretro.so "^v0\.5\.0-netlink[0-9]* $$g$$" '^v0\.5\.0-'; \
		chk dist/cores-experimental/$$p/gambatte_dual_libretro.so "^v0\.5\.0-netdual[0-9]* $$g$$" '^v0\.5\.0-'; \
		chk dist/cores/$$p/gpsp_libretro.so "-netplay-$$s$$" '-netplay-'; \
	done; \
	for a in armv7 aarch64; do for c in gambatte gpsp; do f=dist/compatibility/$$a/$${c}_libretro.so; \
		test -f $$f || continue; \
		case $$c in gambatte) chk $$f "^v0\.5\.0-netlink[0-9]* $$g$$" '^v0\.5\.0-' ;; \
		            gpsp) chk $$f "-netplay-$$s$$" '-netplay-' ;; esac; \
	done; done; \
	[ $$bad = 0 ] || { echo "rebuild with 'make cores' for every platform (and reset any .cache/cores checkout off its pin)"; exit 1; }
	@for c in $(GEARSYSTEM_LINK_CORE) $(GEARSYSTEM_LINK_CORE32); do test -f $$c || { \
		echo "missing $$c - run 'make cores-gearsystem' first"; exit 1; }; done
	@for c in $(RACE_DUAL_CORE) $(RACE_DUAL_CORE32); do test -f $$c || { \
		echo "missing $$c - run 'make cores-race' first"; exit 1; }; done
	@test -f $(WSWAN_DUAL_CORE) || { echo "missing $(WSWAN_DUAL_CORE) - run 'make cores-wswan-dual' first"; exit 1; }
	@# The compatibility set ships RACE and WonderSwan Dual as copies of these
	@# builds (compatibility-link): a rebuild not copied in would ship the old.
	@for c in $(RACE_DUAL_CORE) $(WSWAN_DUAL_CORE) $(RACE_DUAL_CORE32) $(WSWAN_DUAL_CORE32); do \
		a=$$(basename $$(dirname $$c)); f=dist/compatibility/$$a/$$(basename $$c); \
		cmp -s $$c $$f || { echo "stale $$f: not $$c - run 'make compatibility-link'"; exit 1; }; \
	done
	@for c in $(GPSP_PLUS_CORE) $(GPSP_PLUS_CORE32); do test -f $$c || { \
		echo "missing $$c - run 'make cores-gpsp-plus' first"; exit 1; }; done
	@for c in $(SUPERWHIZKID_CORE) $(SUPERWHIZKID_CORE32) $(SUPERWHIZKID_DUAL_CORE) $(SUPERWHIZKID_DUAL_CORE32); do test -f $$c || { \
		echo "missing $$c - run 'make cores-superwhizkid' first"; exit 1; }; done
	@# Every platform's mGBA and mGBA Dual on the pin: a release build once
	@# mixed three mGBA builds, so a Brick and a Smart Pro S ran different
	@# mGBA Dual in one session.
	@m=$$(echo $(MGBA_REV) | cut -c1-9); for p in $(MGBA_PLATFORMS); do \
		for f in dist/cores/$$p/mgba_libretro.so dist/cores-experimental/$$p/mgba_dual_libretro.so; do \
			test -f $$f || { echo "missing mGBA core $$f"; exit 1; }; \
			strings -n 6 $$f 2>/dev/null | grep -q -- "-$$m" || { \
				echo "stale mGBA core $$f: want $$m, has '$$(strings -n 4 $$f | grep -m1 '^0\.1[0-9]')' - run 'make cores-mgba cores-mgba-dual'"; exit 1; }; \
		done; \
	done

# Varnish's overlay alone, without its ffmpeg: recording is Varnish's own
# feature and the full Varnish.pak brings it. Built with the same pinned
# toolchain images as everything else here.
varnish:
	@test -f "$(VARNISH)/ports/tg5040/Makefile" || { \
		echo "Varnish source not found at $(VARNISH) - set VARNISH=/path/to/nextui-varnish-pak"; exit 1; }
	@for p in $(VARNISH_PLATFORMS); do \
		echo "== varnish $$p"; \
		img=$$(bash -c '. "$(BUILDER)/platforms.conf" && platform_image "$$1"' _ $$p) || exit 1; \
		tc=$$(echo $$p | tr a-z A-Z)_TOOLCHAIN; \
		$(MAKE) -s -C "$(VARNISH)" $$p $$tc="$$img" >/dev/null || exit 1; \
		out=dist/varnish/$$p; rm -rf $$out; mkdir -p $$out/include $$out/scripts; \
		cp "$(VARNISH)/build/$$p/varnish" "$(VARNISH)/build/$$p/varnish_overlay.so" \
		   "$(VARNISH)/launch.sh" "$(VARNISH)/pak.json" "$(VARNISH)/LICENSE" $$out/ && \
		cp "$(VARNISH)/include/varnish.h" $$out/include/ && \
		cp "$(VARNISH)/scripts/varnish.sh" $$out/scripts/ || exit 1; \
	done
	@ls -la dist/varnish/*/varnish | awk '{printf "   %-46s %s bytes\n", $$NF, $$5}'

# The quick menu is compiled against app/nextui/varnish.h, a copy of the bundled
# Varnish's header: they must agree, or the menu speaks a protocol the
# installed daemon does not.
check-varnish:
	@for p in $(VARNISH_PLATFORMS); do \
		test -x dist/varnish/$$p/varnish || { \
			echo "missing dist/varnish/$$p - run 'make varnish' first"; exit 1; }; \
		[ "$$(sed 1,4d app/nextui/varnish.h)" = "$$(sed 1d dist/varnish/$$p/include/varnish.h)" ] || { \
			echo "app/nextui/varnish.h differs from the bundled Varnish's header - update it from there"; exit 1; }; \
	done

check-shim-%:
	@test -f bin/$*/netplay_shim.so || { \
		echo "missing bin/$*/netplay_shim.so - run 'make shim' first"; exit 1; }

check-app-%:
	@test -f bin/$*/netplay.elf || { \
		echo "missing bin/$*/netplay.elf - run 'make app' first"; exit 1; }
	@test -f bin/$*/netplay-broker.elf || { \
		echo "missing bin/$*/netplay-broker.elf - run 'make app' first"; exit 1; }
	@test -f bin/$*/netplay-quickmenu.elf || { \
		echo "missing bin/$*/netplay-quickmenu.elf - run 'make app' first"; exit 1; }

check-cable-%:
	@test -f bin/$*/netplay-cable.elf || { \
		echo "missing bin/$*/netplay-cable.elf - run 'make app' first"; exit 1; }

check-spruce-cable-tg5040:
	@test -f bin/spruce/tg5040/netplay-cable.elf || { \
		echo "missing spruce Brick cable daemon - run 'make app-spruce' first"; exit 1; }
	@test -f bin/spruce/h700/netplay-cable.elf || { \
		echo "missing spruce H700 cable daemon - run 'make app-spruce' first"; exit 1; }

clean:
	rm -rf dist
