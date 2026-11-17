#!/bin/sh
# One headless shared-screen session between two devices: the shim, a real
# core and shim/test/harness.c as the frontend on each, over whatever network
# joins them. No UI, no screen: what it measures is the shim's own pacing and
# rollback lines and whether the two cores stay in sync.
#
#   HOST="ssh root@A" CLIENT="ssh root@B" HOST_ADDR=A \
#       testing/rollback/pair.sh <label> <core.so> <rom> <frames> [session lines...]
#
# HOST and CLIENT are complete ssh commands. Both devices hold the same files
# in $DIR (default /tmp/rb/pair): harness, netplay_shim.so, the core, the ROM.
# Session lines apply to both devices, e.g. rollback=1 rollback_delay=2
# input_delay=5. Logs land in $OUT/<label>-{host,client}.log.
set -u
label=$1 core=$2 rom=$3 frames=$4
shift 4
DIR=${DIR:-/tmp/rb/pair}
OUT=${OUT:-build/rb/pairs}
PORT=${PORT:-55937}
mkdir -p "$OUT"
lines=$(printf '%s\\n' "$@")
side() { # role seed peer-line
	echo "cd $DIR && printf 'role=$1\\nport=$PORT\\nmode=netplay\\n$3$lines' > $label-$1.session && \
HARNESS_HELD_INPUT=$2 HARNESS_ROM=$DIR/$rom NETPLAY_REAL_CORE=$DIR/$core \
NETPLAY_SESSION=$DIR/$label-$1.session ${EXTRA_ENV:-} HARNESS_FPS=60 ./harness ./netplay_shim.so $frames 0 2>&1 | grep -v '^fe:\\|^FAIL: av_info'"
}
$HOST "$(side host 1 '')" > "$OUT/$label-host.log" 2>&1 &
h=$!
sleep 2
$CLIENT "$(side client 2 "peer=$HOST_ADDR\\n")" > "$OUT/$label-client.log" 2>&1 &
c=$!
wait $h; wait $c
for s in host client; do
	f="$OUT/$label-$s.log"
	echo "-- $label $s: $(grep -c 'in sync at frame' "$f") in sync, $(grep -c DESYNC "$f") desync"
	grep -h 'rollback offered\|rollback not\|rollback agreed\|rollback ended\|rollback: asking\|link rtt\|agreed input delay\|session totals' "$f" | sed 's/^\[[0-9:.]*\] \[netplay-shim\] /   /'
	# Whole pacing reports only: the tail of a session is one side leaving.
	sed -n 's/.*pacing: \([0-9]*\) frames in \([0-9]*\)ms.*stalled \([0-9]*\) frames.*longest \([0-9]*\),.*delay \([0-9]*\)$/\1 \2 \3 \4 \5/p' "$f" |
		awk '{f+=$1; ms+=$2; s+=$3; if ($4>l) l=$4; d=$5} END {if (NR) printf "   reports: %d frames at %.1f fps, stalled %d (%.1f%%), longest %d, delay %d\n", f, f*1000/ms, s, 100*s/(f+s), l, d}'
	grep 'rollback: [0-9]' "$f" | sed 's/.*rollback: //; s/[(),]//g' |
		awk '{r+=$1; p+=$3; if ($7>d) d=$7; g+=$8; h+=$10; w=$13; run=$15; rp=$17; sv=$19; ld=$21; if ($25>t) t=$25}
		     END {if (NR) printf "   rollback: %d rollbacks, %d replayed (deepest %d), %d predicted, %d held, window %d, run %d replay %d save %d load %d us, worst tick %d us\n", r, p, d, g, h, w, run, rp, sv, ld, t}'
done
