#!/bin/sh
# launcher/nextui/dsp-shadow.sh, the session wrapper dsp-hook.sh mounts over an
# upstream DSP.pak's DSperate: the arguments and environment it gives the real
# binary, the governor it pins and puts back, the log it archives, and a TERM
# reaching DSperate. Host-only; pre-launch.sh is a stub that records the call.
set -eu

HERE=$(cd "$(dirname "$0")/.." && pwd)
ROOT=$(mktemp -d)
trap 'rm -rf "$ROOT"' EXIT
SD="$ROOT/card"
NP="$SD/Tools/tg5040/Netplay.pak"
STATE="$SD/.userdata/shared/Netplay"
STASH="$ROOT/stash"
CPU="$ROOT/cpufreq"
OUT="$ROOT/out"
LOGS="$SD/.userdata/tg5040/logs"
mkdir -p "$NP/launcher" "$STATE" "$STASH" "$CPU/policy0" "$LOGS"
cp "$HERE/launcher/common/state-path.sh" "$NP/launcher/"
cat > "$NP/launcher/pre-launch.sh" <<'EOF'
echo pre-launch >> "$TEST_OUT.pre"
EOF
echo "$NP" > "$STASH/active-pak"
echo schedutil > "$CPU/policy0/scaling_governor"
SHADOW="$HERE/launcher/nextui/dsp-shadow.sh"

# The real DSperate: records its arguments, the LAN environment and the
# governor it ran under. The strings make it read as v3.5.0 or later.
fake_dsperate() {
	cat > "$STASH/dsperate" <<EOF
#!/bin/sh
# ${1:---lan-host --lan-join DS_LAN_TIMEOUT_MS}
printf '%s\n' "\$*" > "\$TEST_OUT"
printf 'timeout=%s verbose=%s\n' "\${DS_LAN_TIMEOUT_MS:-}" "\${DS_VERBOSE:-}" >> "\$TEST_OUT"
cat "$CPU/policy0/scaling_governor" >> "\$TEST_OUT"
if [ -n "\${TEST_HOLD:-}" ]; then
	trap 'echo term >> "\$TEST_OUT"; exit 0' TERM
	: > "\$TEST_OUT.ready"
	while :; do sleep 0.1; done
fi
exit 7
EOF
	chmod 755 "$STASH/dsperate"
}
fake_dsperate

run() {
	rm -f "$OUT" "$OUT.pre"
	set +e
	TEST_OUT="$OUT" SDCARD_PATH="$SD" PLATFORM=tg5040 NETPLAY_STATE="$STATE" \
		NETPLAY_DSP_STASH="$STASH" NETPLAY_DSP_CPUFREQ="$CPU" NETPLAY_DSP_FB="$ROOT/no-fb" \
		LOGS_PATH="$LOGS" sh "$SHADOW" "$@" >/dev/null 2>&1
	rc=$?
	set -e
}
fail=0
check() { if [ "$2" = "$3" ]; then echo "  ok   $1"; else echo "  FAIL $1 (got '$2', want '$3')"; fail=1; fi; }
line() { sed -n "${1}p" "$OUT"; }

echo '== DSperate under the DSP.pak session wrapper'
run /roms/mariokart.nds --fullscreen
check "no session: arguments unchanged" "$(line 1)" "/roms/mariokart.nds --fullscreen"
check "no session: no LAN environment" "$(line 2)" "timeout= verbose="
check "no session: pre-launch not run" "$(test -f "$OUT.pre" && echo ran || echo no)" no
check "no session: DSperate's exit status" "$rc" 7

printf 'role=host\nadhoc_ssid=netplay-AB12\nsession_id=00ff\n' > "$STATE/session"
run /roms/mariokart.nds --fullscreen
check "host: --lan-host and a fresh boot" "$(line 1)" "/roms/mariokart.nds --fullscreen --lan-host Netplay --no-autoload"
check "host over ad hoc: 50 ms MP wait" "$(line 2)" "timeout=50 verbose="
check "host: pre-launch re-joins the network" "$(cat "$OUT.pre")" pre-launch
check "governor pinned while DSperate runs" "$(line 3)" performance
check "governor put back afterwards" "$(cat "$CPU/policy0/scaling_governor")" schedutil
check "session: DSperate's exit status" "$rc" 7

printf 'role=client\npeer=10.0.0.1\n' > "$STATE/session"
run /roms/mariokart.nds --fullscreen --load-state /states/mk.0.dss
check "guest: --lan-join, the picked state kept" "$(line 1)" \
	"/roms/mariokart.nds --fullscreen --load-state /states/mk.0.dss --lan-join 10.0.0.1"
check "guest through an access point: 100 ms" "$(line 2)" "timeout=100 verbose="

printf 'role=client\npeer=10.0.0.1;reboot\n' > "$STATE/session"
run /roms/mariokart.nds
check "an unusable host address plays offline" "$(line 1)" "/roms/mariokart.nds"

printf 'role=host\ndsp_lan_timeout_ms=80\n' > "$STATE/session"
run /roms/mariokart.nds --no-autoload
check "the session's own MP wait" "$(line 2)" "timeout=80 verbose="
check "no second --no-autoload" "$(line 1)" "/roms/mariokart.nds --no-autoload --lan-host Netplay"

printf 'role=host\n' > "$STATE/session"
printf 'dsperate=0\n' > "$STATE/settings"
run /roms/mariokart.nds
check "DSperate off in Netplay plays offline" "$(line 1)" "/roms/mariokart.nds"
rm -f "$STATE/settings"

fake_dsperate "3.0.5"
run /roms/mariokart.nds
check "a DSperate without the LAN fixes plays offline" "$(line 1)" "/roms/mariokart.nds"
fake_dsperate

printf 'role=host\nverbose_logs=1\nsession_id=00ff\n' > "$STATE/session"
echo "pak log" > "$LOGS/DSP.txt"
run "/roms/Mario Kart DS.nds"
check "verbose logs: DSperate's own logging on" "$(line 2)" "timeout=100 verbose=1"
archived=$(ls "$LOGS/netplay-games/Mario_Kart_DS.nds/00ff/" 2>/dev/null | grep -c -- '-host-' || :)
check "verbose logs: the pak's log archived per game and session" "$archived" 1

# The pak's own cleanup sends TERM by name; DSperate has to get it (it writes
# the battery save then) and the governor still has to come back.
printf 'role=host\n' > "$STATE/session"
rm -f "$OUT" "$OUT.ready"
TEST_HOLD=1 TEST_OUT="$OUT" SDCARD_PATH="$SD" PLATFORM=tg5040 NETPLAY_STATE="$STATE" \
	NETPLAY_DSP_STASH="$STASH" NETPLAY_DSP_CPUFREQ="$CPU" NETPLAY_DSP_FB="$ROOT/no-fb" \
	LOGS_PATH="$LOGS" sh "$SHADOW" /roms/mariokart.nds >/dev/null 2>&1 &
wrapper=$!
n=0
while [ ! -f "$OUT.ready" ] && [ $n -lt 50 ]; do sleep 0.1; n=$((n + 1)); done
kill -TERM "$wrapper"
wait "$wrapper" || :
check "TERM reaches DSperate" "$(tail -n 1 "$OUT")" term
check "governor put back after TERM" "$(cat "$CPU/policy0/scaling_governor")" schedutil

echo '== which DSP.pak dsp-hook.sh covers'
cp "$HERE/launcher/nextui/mount-common.sh" "$NP/launcher/"
BIN="$SD/Emus/tg5040/DSP.pak/tg5040/dsperate"
mkdir -p "${BIN%/*}"
targets() {
	SDCARD_PATH="$SD" PLATFORM=tg5040 NETPLAY_PAK="$NP" NETPLAY_DSP_STASH="$ROOT/hook-stash" \
		sh "$HERE/launcher/nextui/dsp-hook.sh" targets
}
printf 'dsperate 4.4.2 --lan-host --lan-join DS_LAN_TIMEOUT_MS\n' > "$BIN"
check "an upstream DSperate with the LAN fixes is covered" "$(targets)" "$BIN"
printf 'dsperate 3.0.5\n' > "$BIN"
check "one without them is left alone" "$(targets)" ""
printf 'dsperate 3.0.5 --lan-host --lan-join DS_LAN_TIMEOUT_MS\n' > "$BIN"
printf 'netplay-dsp-v1\ncore_sha256=%s\n' "$(sha256sum "$BIN" | cut -d' ' -f1)" > "$SD/Emus/tg5040/DSP.pak/.netplay-installed"
check "Netplay's own DSP.pak is left alone" "$(targets)" ""
printf 'dsperate 4.4.2 --lan-host --lan-join DS_LAN_TIMEOUT_MS\n' > "$BIN"
check "an update unzipped over it (stale marker) is covered" "$(targets)" "$BIN"

exit $fail
