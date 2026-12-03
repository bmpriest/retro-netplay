# Netplay's front end on Onion (RedOnion): netplay-ui, drawn with Miyoo-UI.
#
# On the host (Docker):
#   make                  cross-compile in the Miyoo Mini toolchain container
#                         into ../../bin/onion/my285/netplay-ui
#   make MUI_DIR=<path>   Miyoo-UI checkout (default: found beside this repo)
#   make clean
#
# The engine it drives (netplay.elf, FIRMWARE=onion) is built by the top-level
# Makefile's app-onion with the A30 toolchain; this binary needs Onion's SDL
# 1.2, which only the Miyoo Mini toolchain's sysroot has.

DOCKER_IMAGE  ?= aemiii91/miyoomini-toolchain:latest
TOOLCHAIN_DIR := /opt/miyoomini-toolchain
SYSROOT       := $(TOOLCHAIN_DIR)/usr/arm-linux-gnueabihf/sysroot
CROSS_COMPILE ?= $(TOOLCHAIN_DIR)/usr/bin/arm-linux-gnueabihf-

TARGET    := netplay-ui
OUT_DIR   ?= ../../bin/onion/my285
BUILD_DIR := build

ifeq ($(wildcard $(TOOLCHAIN_DIR)),)
# ---------------------------------------------------------------- host side

# Miyoo-UI: an explicit MUI_DIR, else the community-paks checkout beside
# my-paks (from the main checkout or a .worktrees/ one).
MUI_CANDIDATES := $(MUI_DIR) $(CURDIR)/../../../../community-paks/Miyoo-UI \
                  $(CURDIR)/../../../../../community-paks/Miyoo-UI \
                  $(HOME)/dev/sbcs/community-paks/Miyoo-UI
MUI_HOST_DIR := $(firstword $(foreach d,$(MUI_CANDIDATES),$(if $(wildcard $(d)/mui.mk),$(abspath $(d)))))
REPO_DIR     := $(abspath $(CURDIR)/../..)

# As the calling user, so build output stays theirs.
DOCKER_RUN := docker run --rm --platform linux/amd64 --user $(shell id -u):$(shell id -g) \
	-v "$(REPO_DIR)":/work/netplay -v "$(MUI_HOST_DIR)":/work/Miyoo-UI \
	-w /work/netplay/app/onion $(DOCKER_IMAGE)

all:
	@test -n "$(MUI_HOST_DIR)" || { echo "Miyoo-UI not found: set MUI_DIR"; exit 1; }
	$(DOCKER_RUN) make -j4 MUI_DIR=/work/Miyoo-UI _build
	@# The fonts res/fonts must hold beside the binary (dist-onion ships them).
	@mkdir -p $(BUILD_DIR)/fonts && cp "$(MUI_HOST_DIR)"/res/fonts/* $(BUILD_DIR)/fonts/
	@echo "Miyoo-UI: $(MUI_HOST_DIR) ($$(git -C "$(MUI_HOST_DIR)" rev-parse --short HEAD 2>/dev/null))"

clean:
	rm -rf $(BUILD_DIR) $(OUT_DIR)/$(TARGET)

.PHONY: all clean

else
# ----------------------------------------------------------- container side

CC    := $(CROSS_COMPILE)gcc
AR    := $(CROSS_COMPILE)ar
STRIP := $(CROSS_COMPILE)strip

CFLAGS  := -std=gnu99 -O2 -g -Wall -Wextra -Wno-format-truncation \
	-marm -march=armv7-a -mtune=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard \
	-I$(SYSROOT)/usr/include -MMD -MP
LDFLAGS := -L$(SYSROOT)/usr/lib -Wl,-rpath-link,$(SYSROOT)/usr/lib
LDLIBS  := -lSDL_ttf -lSDL_image -lSDL -lpthread -ldl -lm

include $(MUI_DIR)/mui.mk
CFLAGS += $(MUI_CFLAGS)

OBJS := $(BUILD_DIR)/obj/main.o $(BUILD_DIR)/obj/theme.o

_build: $(OUT_DIR)/$(TARGET)

$(BUILD_DIR)/$(TARGET): $(OBJS) $(MUI_LIB)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(OUT_DIR)/$(TARGET): $(BUILD_DIR)/$(TARGET)
	@mkdir -p $(OUT_DIR)
	$(STRIP) -o $@ $<
	@echo "built $@"

$(BUILD_DIR)/obj/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

-include $(OBJS:.o=.d)

.PHONY: _build
endif
