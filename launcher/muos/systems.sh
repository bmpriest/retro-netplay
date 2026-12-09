#!/bin/sh
#
# What muOS runs for a system.
#
#   systems.sh core <TAG>    the libretro core muOS loads for the system, as
#                            "<name>" (without _libretro.so); nothing, exit 1,
#                            when muOS has no libretro core for it
#
# TAG is Netplay's system tag, which muOS's ROM folders carry in brackets
# (ROMS/Nintendo Entertainment System (FC)). The folder's core assignment
# (/opt/muos/share/info/content/<folder>/core.cfg, first line the core) wins;
# a folder never assigned falls back to muOS's default for the system:
# assign.json names the system for the lowercased tag, and core.json that
# system's default libretro core. A per-game assignment (<rom>.cfg) is not
# followed: sessions use the system's core. Pickles and RetroArch load the
# same cores, so the runtime does not matter here.

[ "$1" = core ] && [ -n "$2" ] || { echo "usage: systems.sh core <TAG>" >&2; exit 2; }
tag=$2
: "${MUOS_DEVICE_CONFIG:=/opt/muos/device/config}"
: "${MUOS_SHARE:=/opt/muos/share}"
: "${MUOS_STORE:=/run/muos/storage}"

# The folder's assignment, on whichever card holds the folder.
for m in "$(cat "$MUOS_DEVICE_CONFIG/storage/rom/mount" 2>/dev/null)" \
         "$(cat "$MUOS_DEVICE_CONFIG/storage/sdcard/mount" 2>/dev/null)"; do
	[ -n "$m" ] && [ -d "$m/ROMS" ] || continue
	for d in "$m/ROMS"/*"($tag)"; do
		[ -d "$d" ] || continue
		cfg="$MUOS_SHARE/info/content/${d##*/}/core.cfg"
		[ -f "$cfg" ] || continue
		core=$(sed -n '1s/_libretro\.so[[:space:]]*$//p' "$cfg")
		case "$core" in ''|ext-*|*/*) continue ;; esac
		echo "$core"
		exit 0
	done
done

# muOS's default for the system.
command -v jq >/dev/null 2>&1 || exit 1
key=$(printf '%s' "$tag" | tr 'A-Z' 'a-z')
for assign in "$MUOS_STORE/info/manifest/assign.json" "$MUOS_SHARE/info/manifest/assign.json"; do
	[ -f "$assign" ] || continue
	system=$(jq -r --arg k "$key" '.[$k] // empty' "$assign" 2>/dev/null)
	[ -n "$system" ] && break
done
[ -n "$system" ] || exit 1
for coredb in "$MUOS_STORE/info/manifest/core.json" "$MUOS_SHARE/info/manifest/core.json"; do
	[ -f "$coredb" ] || continue
	so=$(jq -r --arg s "$system" '.[$s] // empty | .libretro[.default].core // empty' "$coredb" 2>/dev/null)
	[ -n "$so" ] && break
done
core=${so%_libretro.so}
[ -n "$core" ] && [ "$core" != "$so" ] || exit 1
echo "$core"
