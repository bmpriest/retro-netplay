#!/bin/sh
#
# Run an ad-hoc two-device (or --solo) test for ANY core and ANY ROM via DevBridge.
#
#   probe.sh [options] HOST_ADDR GUEST_ADDR EMU ROM_FILE
#   probe.sh --solo [options] HOST_ADDR EMU ROM_FILE
#
# Options:
#   --core NAME         Select a Spruce core/emulator option in Emu/EMU/config.json
#                       (e.g. armn64, mupen64plus_next, mupen64plus-pow2,
#                       Flycast-libretro, Flycast2024-libretro, Flycast-standalone).
#   --core-path PATH    Force retroarch.sh to load an arbitrary .so on device
#                       (prefix with local: to push a local .so to /tmp/netplay-exp/).
#   --allow-any-core    Touch /tmp/netplay/allow-any-core so retroarch.sh shims
#                       cores outside the release whitelist.
#   --arm MODE          Arm Netplay before launching (wifi|adhoc) and end on exit.
#   --beta              Use Netplay-Beta (default: 1).
#   --release           Use release Netplay (NETPLAY_BETA=0).
#   --boot SECS         Wait after game open before keys/play (default: 15).
#   --play SECS         Wait/play duration before checking logs (default: 25).
#   --keys "STEPS"      Optional keys.sh steps on host after boot (e.g. "start:0.3:2").
#   --guest-keys "STEPS" keys.sh steps on the guest after --keys (e.g. player 2 picking).
#   --keys2 "STEPS"     More host keys.sh steps after --guest-keys.
#   --guest-cmd "CMD"   A shell command run on the guest after --keys2 (e.g. stick input).
#   --host-cmd "CMD"    The same on the host (use keys.sh --bg to overlap --gameplay).
#   --gameplay "KEYS"   Optional gameplay.sh keys on both devices during --play.
#   --mode MODE         Log check mode: shared|instanced|link|raw (default: raw).
#   --min-fps N         Minimum FPS for check.sh (default: 0).
#   --solo              Run on HOST_ADDR only (no guest, no netplay arming).
#   --tag NAME          Label for output directory (default: EMU-CORE).
#   --keep-session      Do not end the Netplay session on exit.
#   --expect "PHASE:REF[:THRESHOLD]"
#                       After PHASE's screenshot (after-keys, after-guest-keys or
#                       after-keys2), the host's screen must match REF (DevBridge
#                       VERIFY, default threshold 10). If it does not, the game is
#                       quit there, the rest is skipped and the probe exits 3
#                       ("EXPECT FAILED"), e.g. a menu that went to 1P instead of 2P.
#   --expect-split "PHASE[:SECS]"
#                       After PHASE, take host screenshots every 2 s for up to SECS
#                       (default 30) until one shows a horizontal split screen
#                       (split-screen.py: dark divider mid-screen, picture above
#                       and below). None: quit the game, exit 3 as --expect.

set -eu
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$HERE/../.." && pwd)
if [ -z "${DEVBRIDGE:-}" ]; then
	if [ -d "$ROOT/../DevBridge.pak" ]; then DEVBRIDGE=$ROOT/../DevBridge.pak
	elif [ -d "$ROOT/../../DevBridge.pak" ]; then DEVBRIDGE=$ROOT/../../DevBridge.pak
	else DEVBRIDGE=$ROOT/../DevBridge.pak
	fi
fi
HELPERS=/tmp/netplay-devbridge
OUT=$ROOT/testing/results/probe

core= core_path= allow_any=0 arm_mode= beta=1 boot_s=15 play_s=25
keys_steps= guest_keys= keys2_steps= guest_cmd= host_cmd= gameplay_keys= mode=raw min_fps=0 solo=0 tag= keep_session=0 expect= expect_split=
port=22 identity=$HOME/.ssh/id_ed25519 user=root

while [ $# -gt 0 ]; do
	case $1 in
	--core) core=$2; shift ;;
	--core-path) core_path=$2; shift ;;
	--allow-any-core) allow_any=1 ;;
	--arm) arm_mode=$2; shift ;;
	--beta) beta=1 ;;
	--release) beta=0 ;;
	--boot) boot_s=$2; shift ;;
	--play) play_s=$2; shift ;;
	--keys) keys_steps=$2; shift ;;
	--guest-keys) guest_keys=$2; shift ;;
	--keys2) keys2_steps=$2; shift ;;
	--guest-cmd) guest_cmd=$2; shift ;;
	--host-cmd) host_cmd=$2; shift ;;
	--gameplay) gameplay_keys=$2; shift ;;
	--mode) mode=$2; shift ;;
	--min-fps) min_fps=$2; shift ;;
	--solo) solo=1 ;;
	--tag) tag=$2; shift ;;
	--keep-session) keep_session=1 ;;
	--expect) expect=$2; shift ;;
	--expect-split) expect_split=$2; shift ;;
	--port) port=$2; shift ;;
	--identity) identity=$2; shift ;;
	--user) user=$2; shift ;;
	-h|--help) sed -n '3,43p' "$0"; exit 0 ;;
	-*) echo "unknown option: $1" >&2; exit 2 ;;
	*) break ;;
	esac
	shift
done

if [ $solo = 1 ]; then
	[ $# -eq 3 ] || { echo "usage: probe.sh --solo [options] HOST_ADDR EMU ROM_FILE" >&2; exit 2; }
	host=$1; guest=; emu=$2; rom=$3
else
	[ $# -eq 4 ] || { echo "usage: probe.sh [options] HOST_ADDR GUEST_ADDR EMU ROM_FILE" >&2; exit 2; }
	host=$1; guest=$2; emu=$3; rom=$4
fi

[ -f "$DEVBRIDGE/tools/devbridge.py" ] || { echo "DevBridge not found at $DEVBRIDGE" >&2; exit 2; }

dsh() {
	addr=$1; shift
	case $addr in
	adb:*) adb -s "${addr#adb:}" shell "$@" | tr -d '\r' ;;
	*)
		u=$user sp=$port
		case $addr in *@*) u=${addr%@*}; addr=${addr##*@} ;; esac
		case $addr in *:*) sp=${addr##*:}; addr=${addr%:*} ;; esac
		ssh -p "$sp" -i "$identity" -o BatchMode=yes -o ConnectTimeout=10 \
			-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR \
			"$u@$addr" "$@"
		;;
	esac
}

dpush() {
	addr=$1 src=$2 dst=$3
	case $addr in
	adb:*) adb -s "${addr#adb:}" push "$src" "$dst" >/dev/null ;;
	*) dsh "$addr" "cat > '$dst'" < "$src" ;;
	esac
}

devbridge_target() {
	case $1 in
	adb:*) echo "--adb ${1#adb:}=$2" ;;
	*:*) echo "--connect ${1%:*}:$2:${1##*:}" ;;
	*) echo "--connect $1:$2" ;;
	esac
}

ensure_devbridge() {
	addr=$1
	dsh "$addr" '
		is_up() { ps | grep -v grep | grep -q "App/DevBridge"; }
		is_up && exit 0
		printf "%s\n" "cd \"/mnt/SDCARD/App/DevBridge\"; chmod a+x \"launch.sh\"; ./launch.sh" > /tmp/cmd_to_run.sh
		kill -9 $(pidof MainUI) 2>/dev/null || true
		i=0; while [ $i -lt 30 ] && ! is_up; do sleep 0.5; i=$((i+1)); done
		is_up || { echo "DevBridge did not start" >&2; exit 1; }
	'
}

push_helpers() {
	addr=$1
	dsh "$addr" "mkdir -p $HELPERS"
	for f in "$HERE"/device/*.sh; do
		dpush "$addr" "$f" "$HELPERS/$(basename "$f")"
	done
}

targets="$host"
[ -n "$guest" ] && targets="$targets $guest"

for t in $targets; do
	push_helpers "$t"
	ensure_devbridge "$t"
done

# Cleanup trap: always restore core overrides, flags, and beta session.
cleanup() {
	for t in $targets; do
		dsh "$t" "rm -f /tmp/netplay/allow-any-core /tmp/netplay/override-core" >/dev/null 2>&1 || true
		dsh "$t" "sh $HELPERS/sync.sh prompt-restore" >/dev/null 2>&1 || true
		if [ -n "$core" ]; then
			dsh "$t" "sh $HELPERS/spruce-core.sh restore '$emu'" >/dev/null 2>&1 || true
		fi
		if [ -n "$arm_mode" ] && [ $keep_session = 0 ]; then
			dsh "$t" "NETPLAY_BETA=$beta sh $HELPERS/ctl.sh end" >/dev/null 2>&1 || true
		fi
	done
}
trap cleanup EXIT

# Optional: push custom local .so core and set override-core.
if [ -n "$core_path" ]; then
	remote_core=$core_path
	case $core_path in
	local:*)
		local_so=${core_path#local:}
		[ -f "$local_so" ] || { echo "missing local core: $local_so" >&2; exit 1; }
		remote_core="/tmp/netplay-exp/$(basename "$local_so")"
		for t in $targets; do
			dsh "$t" "mkdir -p /tmp/netplay-exp"
			dpush "$t" "$local_so" "$remote_core"
		done
		;;
	esac
	for t in $targets; do
		dsh "$t" "mkdir -p /tmp/netplay && printf '%s\n' '$remote_core' > /tmp/netplay/override-core"
	done
fi

# Arm session if requested.
if [ -n "$arm_mode" ] && [ $solo = 0 ]; then
	echo "== arming ($arm_mode, beta=$beta)"
	for t in $targets; do
		dsh "$t" "NETPLAY_BETA=$beta sh $HELPERS/ctl.sh set verbose_logs 1" >/dev/null
	done
	host_arm=$(dsh "$host" "NETPLAY_BETA=$beta sh $HELPERS/ctl.sh host '$arm_mode'")
	echo "host: $host_arm"
	host_ip=$(dsh "$host" 'ip -4 addr show wlan0 2>/dev/null' | sed -n 's/.*inet \([0-9.]*\).*/\1/p' | head -1)
	if [ "$arm_mode" = wifi ]; then
		[ -n "$host_ip" ] || { echo "host has no wlan0 IP" >&2; exit 1; }
		guest_arm=$(dsh "$guest" "NETPLAY_BETA=$beta sh $HELPERS/ctl.sh join '$host_ip'")
	else
		guest_arm=$(dsh "$guest" "NETPLAY_BETA=$beta sh $HELPERS/ctl.sh join adhoc")
	fi
	echo "guest: $guest_arm"
fi

if [ $allow_any = 1 ]; then
	for t in $targets; do
		dsh "$t" "mkdir -p /tmp/netplay && : > /tmp/netplay/allow-any-core"
	done
fi

if [ -n "$core" ]; then
	for t in $targets; do
		dsh "$t" "sh $HELPERS/spruce-core.sh set '$emu' '$rom' '$core'"
	done
fi

# Record existing netplay logs so we only inspect the new one.
mark_cmd="{ echo '# netplay game logs before this test'; find /mnt/SDCARD/.userdata/*/logs/netplay-games /mnt/SDCARD/Saves/netplay/logs/netplay-games -name '*.log' 2>/dev/null; true; } > $HELPERS/started"
for t in $targets; do
	dsh "$t" "$mark_cmd; rm -f /tmp/netplay-host-*.state; sh $HELPERS/sync.sh prompt-off" || true
	dsh "$t" "[ -x /mnt/SDCARD/App/DevBridge/bin/input-on ] && /mnt/SDCARD/App/DevBridge/bin/input-on" || true
done

expect_phase= expect_ref= expect_threshold=10
if [ -n "$expect" ]; then
	expect_phase=${expect%%:*}; rest=${expect#*:}
	case $rest in
	*:[0-9]*) expect_ref=${rest%:*}; expect_threshold=${rest##*:} ;;
	*) expect_ref=$rest ;;
	esac
	case $expect_phase in
	after-keys|after-guest-keys|after-keys2) ;;
	*) echo "--expect: unknown phase $expect_phase (after-keys, after-guest-keys, after-keys2)" >&2; exit 2 ;;
	esac
	[ -f "$expect_ref" ] || { echo "--expect: no reference image $expect_ref" >&2; exit 2; }
	expect_ref=$(CDPATH= cd -- "$(dirname -- "$expect_ref")" && pwd)/$(basename -- "$expect_ref")
fi
split_phase=${expect_split%%:*} split_secs=30
case $expect_split in *:*) split_secs=${expect_split##*:} ;; esac
case $split_phase in
''|after-keys|after-guest-keys|after-keys2) ;;
*) echo "--expect-split: unknown phase $split_phase" >&2; exit 2 ;;
esac
split_after() { # checks after a phase, in order: screen match, then split screen
	[ "$expect_phase" = "$1" ] && echo "#EXPECT verify"
	[ "$split_phase" = "$1" ] && echo "#EXPECT split"
	true
}

safe_tag=${tag:-"${emu}-${core:-default}"}
safe_tag=$(printf '%s' "$safe_tag" | tr ' /' '--')
session="${safe_tag}-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$OUT"
script=$(mktemp "${TMPDIR:-/tmp}/netplay-probe.XXXXXX")

{
	echo "SESSION $session $OUT"
	echo "all:WAIT_FOR devbridge 30000"
	echo "host:OPEN_GAME $emu \"$emu/$rom\""
	if [ $solo = 0 ]; then
		echo "WAIT 3000"
		echo "guest:OPEN_GAME $emu \"$emu/$rom\""
	fi
	echo "all:WAIT_FOR game 45000"
	echo "WAIT $((boot_s * 1000))"
	echo "all:SCREEN boot"
	if [ -n "$keys_steps" ]; then
		echo "host:TRM sh $HELPERS/keys.sh $keys_steps"
		echo "WAIT 2000"
		echo "all:SCREEN after-keys"
		split_after after-keys
	fi
	if [ -n "$guest_keys" ] && [ $solo = 0 ]; then
		echo "guest:TRM sh $HELPERS/keys.sh $guest_keys"
		echo "WAIT 2000"
		echo "all:SCREEN after-guest-keys"
		split_after after-guest-keys
	fi
	if [ -n "$keys2_steps" ]; then
		echo "host:TRM sh $HELPERS/keys.sh $keys2_steps"
		echo "WAIT 2000"
		echo "all:SCREEN after-keys2"
		split_after after-keys2
	fi
	if [ -n "$guest_cmd" ] && [ $solo = 0 ]; then
		echo "guest:TRM $guest_cmd"
	fi
	if [ -n "$host_cmd" ]; then
		echo "host:TRM $host_cmd"
	fi
	if [ -n "$gameplay_keys" ]; then
		echo "host:TRM sh $HELPERS/gameplay.sh --bg $play_s $gameplay_keys"
		[ $solo = 0 ] && echo "guest:TRM sh $HELPERS/gameplay.sh --bg $play_s $gameplay_keys"
		echo "WAIT $(((play_s + 2) * 1000))"
	else
		echo "WAIT $((play_s * 1000))"
	fi
	echo "all:SCREEN after-play"
	echo "all:TRM sh $HELPERS/quit.sh any"
	echo "all:WAIT_FOR devbridge 30000"
} > "$script"

echo "== running probe: $session (emu=$emu core=${core:-default} rom=$rom)"
db_args="$(devbridge_target "$host" host)"
[ $solo = 0 ] && db_args="$db_args $(devbridge_target "$guest" guest)"

# shellcheck disable=SC2086
devbridge_run() { # <script>
	python3 -P "$DEVBRIDGE/tools/devbridge.py" --identity "$identity" --port "$port" \
		--user "$user" $db_args --keep-going run "$1"
}
run_rc=0
# The script runs in parts, split at each "#EXPECT KIND" line; after a part,
# its check runs, and a failed check quits the game there (the menu took a
# wrong turn; playing it out proves nothing) and the probe exits 3.
part=$(mktemp "${TMPDIR:-/tmp}/netplay-probe.XXXXXX")
session_line=$(head -1 "$script")
expect_fail() {
	echo "EXPECT FAILED: $1; quitting the game"
	printf '%s\nall:TRM sh %s/quit.sh any\nall:WAIT_FOR devbridge 30000\n' \
		"$session_line" "$HELPERS" > "$part"
	devbridge_run "$part" || true
	run_rc=3
}
check_verify() {
	printf '%s\nhost:VERIFY %s threshold=%s\n' "$session_line" "$expect_ref" "$expect_threshold" > "$part"
	if devbridge_run "$part"; then
		echo "expect: host screen after $expect_phase matches $(basename "$expect_ref")"
	else
		expect_fail "host screen after $expect_phase does not match $(basename "$expect_ref")"
	fi
}
check_split() {
	end=$(( $(date +%s) + split_secs )) k=0
	while :; do
		k=$((k + 1))
		printf '%s\nhost:SCREEN split-check-%s\n' "$session_line" "$k" > "$part"
		devbridge_run "$part" >/dev/null 2>&1 || true
		shot=$OUT/$session/split-check-$k-host.png
		if [ -f "$shot" ] && verdict=$(python3 "$HERE/split-screen.py" "$shot"); then
			echo "expect: $verdict (split-check-$k)"
			return 0
		fi
		[ "$(date +%s)" -ge "$end" ] && break
		sleep 2
	done
	expect_fail "no split screen after $split_phase within ${split_secs}s (${verdict:-no screenshot})"
}
rest=$script
while [ $run_rc != 3 ]; do
	kind=$(sed -n 's/^#EXPECT //p' "$rest" | head -1)
	if [ -z "$kind" ]; then
		devbridge_run "$rest" || run_rc=$?
		break
	fi
	sed '/^#EXPECT /q' "$rest" | grep -v '^#EXPECT ' > "$part"
	devbridge_run "$part" || run_rc=$?
	next=$(mktemp "${TMPDIR:-/tmp}/netplay-probe.XXXXXX")
	{ echo "$session_line"; sed '1,/^#EXPECT /d' "$rest"; } > "$next"
	[ "$rest" != "$script" ] && rm -f "$rest"
	rest=$next
	case $kind in
	verify) check_verify ;;
	split) check_split ;;
	esac
done
[ "$rest" != "$script" ] && rm -f "$rest"
rm -f "$part"
rm -f "$script"

# Summarize netplay logs from host (and guest).
summarize_log() {
	role=$1 addr=$2
	echo "--- $role netplay log summary ---"
	dsh "$addr" '
		MARK=/tmp/netplay-devbridge/started
		log=$(find /mnt/SDCARD/Saves/netplay/logs/netplay-games -name "*.log" 2>/dev/null | grep -vxF -f "$MARK" | sort | tail -1)
		if [ -z "$log" ]; then
			echo "(no netplay game log produced - standalone or unshimmed)"
			exit 0
		fi
		echo "log: $log"
		grep -E "loaded real core|core:|serialize|state|ROM and core identity|pacing:|stalled|desync|disagree|diverg|rollback|Cannot|cannot|error|ERROR|FAIL|continued this game solo|session totals" "$log" | head -n 40
	'
}

summarize_log host "$host"
[ $solo = 0 ] && summarize_log guest "$guest"

if [ "$mode" != raw ] && [ $solo = 0 ]; then
	# The game log's folder is the ROM's file name with everything but
	# [A-Za-z0-9._-] made "_" (core-route.sh): match that, not the raw name.
	rom_pat=$(basename "$rom" | sed 's/\.[^.]*$//; s/[^A-Za-z0-9._-]/_/g' | cut -c1-12)
	echo "--- host check.sh ($mode) ---"
	dsh "$host" "sh $HELPERS/check.sh '$mode' '$rom_pat' '$min_fps'" || run_rc=1
	echo "--- guest check.sh ($mode) ---"
	dsh "$guest" "sh $HELPERS/check.sh '$mode' '$rom_pat' '$min_fps'" || run_rc=1
fi

echo "== probe artifacts: $OUT/$session"
exit $run_rc
