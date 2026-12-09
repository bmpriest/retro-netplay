###########################################################
# Netplay.pak session-setup app
#
# Needs a NextUI checkout: the UI uses GFX_/PAD_ from common/api.c, which is
# compiled straight into minarch and so unreachable from the shim. We compile
# our own copy, exactly as the original pak's app did. The source and platform
# flags must come from the matching NextUI tree because platform.c is part of
# the app and is not a stable external SDK.
#
#   make PLATFORM=tg5040 NEXTUI=/path/to/NextUI [FIRMWARE=spruce]
#
# FIRMWARE=spruce builds the headless engine behind spruce's PyUI front end
# instead: spruce/engine.c with the session control the app shares
# (control.c), no screens and no SDL - it links only libc and libdl.
###########################################################

SUPPORTED_PLATFORMS = tg5040 tg5050 my282 my355 h700
TARGET  = netplay.elf
BROKER_TARGET = netplay-broker.elf
WIFIPS_TARGET = netplay-wifips.elf
QUICKMENU_TARGET = netplay-quickmenu.elf
CABLE_TARGET = netplay-cable.elf
NEXTUI ?= ../../../NextUI

ifeq (,$(PLATFORM))
PLATFORM = $(UNION_PLATFORM)
endif
ifeq (,$(filter $(PLATFORM),$(SUPPORTED_PLATFORMS)))
$(error invalid PLATFORM '$(PLATFORM)'. Supported: $(SUPPORTED_PLATFORMS))
endif
ifeq (,$(CROSS_COMPILE))
$(error missing CROSS_COMPILE - run inside the NextUI toolchain container)
endif

WS       = $(NEXTUI)/workspace
COMMON   = $(WS)/all/common
PLATDIR  = $(WS)/$(PLATFORM)/platform

# This is the platform ABI contract: CPU tuning, SDL/GLES include paths and the
# exact platform libraries. Reconstructing it here had already made tg5050 and
# my355 generic aarch64 builds and missed h700's GLES linking exception.
include $(PLATDIR)/makefile.env

FIRMWARE ?= nextui
SPRUCE_RUNTIME_PLATFORM ?= $(PLATFORM)
ifeq (,$(filter $(FIRMWARE),nextui spruce onion muos))
$(error invalid FIRMWARE '$(FIRMWARE)'. Supported: nextui spruce onion muos)
endif

SOURCE   = main.c control.c netsetup.c linkreq.c cableproto.c engines.c hints.c onboarding.c qoi.c nextui/chordcap.c \
           $(COMMON)/api.c $(COMMON)/utils.c $(COMMON)/config.c $(COMMON)/scaler.c \
           $(PLATDIR)/platform.c

# NEXTUI_SDK_PREFIX is set by build-platforms and holds a libmsettings built
# against the pinned source; the in-tree path is the fallback for a plain
# toolchain container. Both are offered so either environment works.
SDKPREFIX ?= $(NEXTUI_SDK_PREFIX)
INCDIR   = -I. -Inextui -I$(COMMON) -I$(PLATDIR) -I$(WS)/$(PLATFORM)/libmsettings
ifneq (,$(SDKPREFIX))
INCDIR  += -I$(SDKPREFIX)/include
endif

# Internet play: the app's join and the broker's serving run over the shim's
# encrypted transport (inet.c on ENet, sealed by pipe.c), and so does the
# session link both daemons hold (sessionlink.c). Only these link it; the
# quick menu and the cable daemon do not, and reach the link's daemon through
# linkreq.c like everything that links netsetup.c.
INTERNET_SOURCE = internet.c sessionlink.c ../shim/inet.c ../shim/turn.c ../shim/pipe.c ../shim/enet_unix.c \
           ../shim/vendor/monocypher/monocypher.c \
           $(addprefix ../shim/vendor/enet/,callbacks.c compress.c host.c list.c packet.c peer.c protocol.c)
INCDIR  += -I../shim -I../shim/vendor/enet/include
SOURCE  += $(INTERNET_SOURCE)

BIN      = ../bin/$(PLATFORM)
ifeq (spruce,$(FIRMWARE))
SOURCE   = spruce/engine.c control.c netsetup.c linkreq.c cableproto.c engines.c $(INTERNET_SOURCE)
BIN      = ../bin/spruce/$(SPRUCE_RUNTIME_PLATFORM)
FIRMWARE_FLAGS = -DNETPLAY_SPRUCE
endif
# Onion (RedOnion): the same headless engine as spruce's - RetroArch behind a
# mounted shadow, cores in RetroArch/.retroarch/cores - with Onion's own
# checks and launcher. Its front end is app/onion (Miyoo-UI), built apart.
ifeq (onion,$(FIRMWARE))
SOURCE   = spruce/engine.c control.c netsetup.c linkreq.c cableproto.c engines.c $(INTERNET_SOURCE)
BIN      = ../bin/onion/$(SPRUCE_RUNTIME_PLATFORM)
FIRMWARE_FLAGS = -DNETPLAY_SPRUCE -DNETPLAY_ONION
endif
# muOS: NextUI's front end (main.c and NextUI's common and platform code) on
# the same hardware, with spruce's engine paths (NETPLAY_SPRUCE: Pickles and
# RetroArch behind one mounted shadow, launcher/muos) and muOS's own
# (NETPLAY_MUOS: cores in /opt/muos/share/core, aarch64 only). The platform
# layer is NextUI's, staged with muOS's pad codes and paths
# (muos/stage-platform.sh), and libmsettings is a stub (muos/msettings.c):
# volume, brightness and display belong to muOS. --ctl still runs headless.
ifeq (muos,$(FIRMWARE))
MUOS_PLATDIR := build/muos-platform/$(PLATFORM)
PLATDIR  = $(MUOS_PLATDIR)
SOURCE  += muos/msettings.c
BIN      = ../bin/muos/$(PLATFORM)
FIRMWARE_FLAGS = -DNETPLAY_SPRUCE -DNETPLAY_MUOS
endif
HEADLESS = $(filter spruce onion,$(FIRMWARE))

CFLAGS  += $(OPT) $(INCDIR) -DPLATFORM=\"$(if $(HEADLESS),$(SPRUCE_RUNTIME_PLATFORM),$(PLATFORM))\" $(FIRMWARE_FLAGS) -std=gnu99
LDFLAGS += -L$(WS)/$(PLATFORM)/libmsettings
ifneq (,$(SDKPREFIX))
LDFLAGS += -L$(SDKPREFIX)/lib
endif
ifeq (nextui,$(FIRMWARE))
LDFLAGS += -lmsettings
endif
LDFLAGS += -lsamplerate -lzip -lpthread -ldl

# The detached broker links netsetup.c for discovery/compatibility logic but no
# frontend, audio, settings-library or archive APIs. Keep its idle process truly
# small instead of loading the setup app's entire SDL/GLES dependency graph.
BROKER_LDFLAGS = $(filter -L%,$(LDFLAGS)) -ldl -lpthread

PRODUCT = $(BIN)/$(TARGET)
BROKER_PRODUCT = $(BIN)/$(BROKER_TARGET)
WIFIPS_PRODUCT = $(BIN)/$(WIFIPS_TARGET)
QUICKMENU_PRODUCT = $(BIN)/$(QUICKMENU_TARGET)
CABLE_PRODUCT = $(BIN)/$(CABLE_TARGET)

all:
	@mkdir -p $(BIN)
ifeq (muos,$(FIRMWARE))
	@rm -rf $(MUOS_PLATDIR)
	@sh muos/stage-platform.sh $(WS)/$(PLATFORM)/platform $(MUOS_PLATDIR)
endif
ifneq (,$(HEADLESS))
	$(CROSS_COMPILE)gcc $(SOURCE) -o $(PRODUCT) $(CFLAGS) $(BROKER_LDFLAGS)
else
	$(CROSS_COMPILE)gcc $(SOURCE) -o $(PRODUCT) $(CFLAGS) $(LDFLAGS)
endif
	@echo "built $(PRODUCT)"
	$(CROSS_COMPILE)gcc broker.c netsetup.c linkreq.c cableproto.c engines.c $(INTERNET_SOURCE) -o $(BROKER_PRODUCT) $(CFLAGS) $(BROKER_LDFLAGS)
	@echo "built $(BROKER_PRODUCT)"
	$(CROSS_COMPILE)gcc wifi-ps.c -o $(WIFIPS_PRODUCT) -O2 -s -Wall -std=gnu99
	@echo "built $(WIFIPS_PRODUCT)"
ifeq (nextui,$(FIRMWARE))
	# Like the broker: netsetup.c's hosting without the frontend. It reads
	# evdev itself and has Varnish draw, so it links no SDL at all.
	$(CROSS_COMPILE)gcc nextui/quickmenu.c netsetup.c linkreq.c cableproto.c engines.c -o $(QUICKMENU_PRODUCT) $(CFLAGS) $(BROKER_LDFLAGS)
	@echo "built $(QUICKMENU_PRODUCT)"
endif
ifneq (,$(filter $(PLATFORM),tg5040 h700))
	$(CROSS_COMPILE)gcc usbnet.c cableproto.c brick-power.c netsetup.c linkreq.c \
		-o $(CABLE_PRODUCT) $(CFLAGS) $(BROKER_LDFLAGS) -lpthread
	@echo "built $(CABLE_PRODUCT)"
endif

clean:
	rm -f ../bin/*/$(TARGET) ../bin/spruce/*/* ../bin/onion/*/* ../bin/muos/*/* ../bin/*/$(BROKER_TARGET) ../bin/*/$(WIFIPS_TARGET) ../bin/*/$(QUICKMENU_TARGET) ../bin/*/$(CABLE_TARGET)

.PHONY: all clean
