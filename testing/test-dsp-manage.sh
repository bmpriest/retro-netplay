#!/bin/sh
set -eu

ROOT=$(mktemp -d)
trap 'rm -rf "$ROOT"' EXIT
SD="$ROOT/card"
NP="$SD/Tools/tg5040/Netplay.pak"
STATE="$SD/.userdata/shared/Netplay"
mkdir -p "$NP/launcher"
cp "$(dirname "$0")/../launcher/common/state-path.sh" "$NP/launcher/"
# DSP.pak keeps one binary per platform directory inside the pak.
for p in tg5040 h700; do
	mkdir -p "$SD/Emus/$p" "$NP/cores/dsp/$p/DSP.pak/$p"
	printf 'new-%s\n' "$p" > "$NP/cores/dsp/$p/DSP.pak/$p/dsperate"
	printf '#!/bin/sh\n' > "$NP/cores/dsp/$p/DSP.pak/launch.sh"
done
# my282 has an Emus directory but no DSP.pak build: it must be left alone.
mkdir -p "$SD/Emus/my282"
mkdir -p "$SD/Emus/tg5040/DSP.pak/tg5040" "$SD/Saves/DSP" "$SD/.userdata/shared/DSP-dsperate"
printf old > "$SD/Emus/tg5040/DSP.pak/tg5040/dsperate"
printf save-old > "$SD/Saves/DSP/game.sav"
printf state-old > "$SD/.userdata/shared/DSP-dsperate/game.0.dss"

run() {
	SDCARD_PATH="$SD" PLATFORM=tg5040 NETPLAY_PAK="$NP" NETPLAY_STATE="$STATE" \
		sh "$PWD/launcher/nextui/pak-manage.sh" dsp "$@"
}

echo '== DSP.pak managed installation'
OUT=$(run status); echo "$OUT" | grep -q '^platform.tg5040=mismatch$'
echo "$OUT" | grep -q '^platform.h700=missing$'
! echo "$OUT" | grep -q 'platform.my282'
echo '  ok   status hashes each platform binary and skips platforms without a build'

run install | grep -q '^ok=1$'
test "$(cat "$SD/Emus/tg5040/DSP.pak/tg5040/dsperate")" = new-tg5040
test "$(cat "$SD/Emus/h700/DSP.pak/h700/dsperate")" = new-h700
test "$(cat "$SD/Emus/tg5040/DSP.pak.bak/tg5040/dsperate")" = old
grep -qx netplay-dsp-v1 "$SD/Emus/h700/DSP.pak/.netplay-installed"
test "$(cat "$STATE/dsp-save-backup"/*/Saves/DSP/game.sav)" = save-old
test "$(cat "$STATE/dsp-save-backup"/*/States/DSP-dsperate/game.0.dss)" = state-old
test -d "$SD/Roms/Nintendo DS (DSP)"
test ! -e "$SD/Emus/my282/DSP.pak"
echo '  ok   installs each built platform, backs up the old pak, saves and states'

OUT=$(run status); echo "$OUT" | grep -q '^mismatch=0$'
echo "$OUT" | grep -q '^managed=1$'
echo '  ok   a fresh install reports managed and matching'

printf save-current > "$SD/Saves/DSP/game.sav"
run restore 1 1 0 >/dev/null
test "$(cat "$SD/Emus/tg5040/DSP.pak/tg5040/dsperate")" = old
test ! -e "$SD/Emus/h700/DSP.pak"
test "$(cat "$SD/Saves/DSP/game.sav")" = save-old
test "$(cat "$STATE/dsp-restore-collisions"/*/saves/game.sav)" = save-current
echo '  ok   restores the original pak and saves, keeping overwritten progress'

# mGBA's bookkeeping is a separate namespace.
test ! -e "$STATE/mgba"
echo '  ok   DSP and mGBA bookkeeping do not overlap'

run install | grep -q '^ok=1$'
OUT=$(run status); echo "$OUT" | grep -q '^present=1$'
echo "$OUT" | grep -q '^backup=1$'
echo '  ok   status reports the pak present and a backup to restore'

run remove | grep -q '^ok=1$'
test ! -e "$SD/Emus/tg5040/DSP.pak"
test ! -e "$SD/Emus/h700/DSP.pak"
test "$(cat "$SD/Emus/tg5040/DSP.pak.bak/tg5040/dsperate")" = old
OUT=$(run status); echo "$OUT" | grep -q '^present=0$'
echo "$OUT" | grep -q '^managed=0$'
echo '  ok   remove deletes DSP.pak and leaves the old copy where install put it'

# A newer DSP.pak unzipped over Netplay's keeps Netplay's marker, but it is the
# player's now: neither restore nor remove deletes it.
run install | grep -q '^ok=1$'
printf 'update 0.3.0\n' > "$SD/Emus/tg5040/DSP.pak/tg5040/dsperate"
OUT=$(run restore 1 0 0)
echo "$OUT" | grep -q '^kept.tg5040=1$'
test "$(cat "$SD/Emus/tg5040/DSP.pak/tg5040/dsperate")" = 'update 0.3.0'
test ! -e "$SD/Emus/h700/DSP.pak"
echo '  ok   restore keeps an update unzipped over Netplay'"'"'s pak, and restores the rest'
rm -rf "$SD/Emus/tg5040/DSP.pak.bak"
run install | grep -q '^ok=1$'
printf 'update 0.3.0\n' > "$SD/Emus/tg5040/DSP.pak/tg5040/dsperate"
OUT=$(run remove)
echo "$OUT" | grep -q '^kept.tg5040=1$'
test "$(cat "$SD/Emus/tg5040/DSP.pak/tg5040/dsperate")" = 'update 0.3.0'
test ! -e "$SD/Emus/h700/DSP.pak"
echo '  ok   remove keeps an updated pak and deletes the one Netplay installed'
rm -rf "$SD/Emus/tg5040/DSP.pak"

echo '== an upstream DSP.pak (DSperate v3.5.0 and later)'
# What josegonzalez's pak 0.3.0 ships: Netplay's LAN fixes are upstream, and
# dsp-hook.sh supplies the session, so it is not a mismatch to "fix".
mkdir -p "$SD/Emus/tg5040/DSP.pak/tg5040"
printf 'upstream --lan-host --lan-join DS_LAN_TIMEOUT_MS\n' > "$SD/Emus/tg5040/DSP.pak/tg5040/dsperate"
OUT=$(run status)
echo "$OUT" | grep -q '^platform.tg5040=upstream$'
echo "$OUT" | grep -q '^upstream=1$'
echo "$OUT" | grep -q '^mismatch=0$'
echo '  ok   a LAN-capable DSperate Netplay did not install is upstream, not a mismatch'

# Under the hook the pak's binary is dsp-shadow.sh; the real one is stashed.
STASH="$ROOT/stash"
mkdir -p "$STASH"
mv "$SD/Emus/tg5040/DSP.pak/tg5040/dsperate" "$STASH/dsperate"
cp "$PWD/launcher/nextui/dsp-shadow.sh" "$SD/Emus/tg5040/DSP.pak/tg5040/dsperate"
OUT=$(NETPLAY_DSP_STASH="$STASH" run status)
echo "$OUT" | grep -q '^platform.tg5040=upstream$'
printf 'upstream 3.0.5\n' > "$STASH/dsperate"
OUT=$(NETPLAY_DSP_STASH="$STASH" run status)
echo "$OUT" | grep -q '^platform.tg5040=mismatch$'
echo '  ok   under the hook, status judges the stashed DSperate, not the wrapper'

printf 'upstream 3.0.5\n' > "$SD/Emus/tg5040/DSP.pak/tg5040/dsperate"
OUT=$(run status)
echo "$OUT" | grep -q '^platform.tg5040=mismatch$'
echo "$OUT" | grep -q '^upstream=0$'
echo '  ok   an older DSperate without the LAN fixes is still a mismatch'

# An update unzipped over Netplay's own pak keeps its marker, which records
# the binary Netplay installed; the binary is the update's.
BIN="$SD/Emus/tg5040/DSP.pak/tg5040/dsperate"
printf 'upstream --lan-host --lan-join DS_LAN_TIMEOUT_MS\n' > "$BIN"
printf 'netplay-dsp-v1\nplatform=tg5040\ncore_sha256=%s\n' "$(printf 'netplay 3.0.5' | sha256sum | cut -d' ' -f1)" \
	> "$SD/Emus/tg5040/DSP.pak/.netplay-installed"
OUT=$(run status)
echo "$OUT" | grep -q '^platform.tg5040=upstream$'
echo '  ok   an update unzipped over Netplay'"'"'s pak (stale marker) is upstream'

printf 'netplay-dsp-v1\nplatform=tg5040\ncore_sha256=%s\n' "$(sha256sum "$BIN" | cut -d' ' -f1)" \
	> "$SD/Emus/tg5040/DSP.pak/.netplay-installed"
OUT=$(run status)
echo "$OUT" | grep -q '^platform.tg5040=mismatch$'
echo '  ok   Netplay'"'"'s own build, as its marker records it, is judged by hash as before'
