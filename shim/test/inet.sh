#!/bin/sh
# netlink over the internet transport (transport=enet, shim/inet.c): two
# harnesses loading the real shim and the fake core, paired through the
# encrypted pipe on loopback, netlink's stream bridged over ENet and its
# input datagrams sealed beside it.
#
#   ./inet.sh
#
# Checks: a shared-screen session completes in sync with each side's buttons
# reaching the other; inputs crossed as sealed datagrams, not the stream; and
# a guest with a wrong passkey is refused and never connects, and the host's
# five-attempt limit holds across pairings and processes.

set -u
cd "$(dirname "$0")"

CC="${CC:-cc}"
FRAMES="${FRAMES:-1200}"
FRAME_MS="${FRAME_MS:-5}"
OUT=$(mktemp -d)
PORT=${PORT:-$((43000 + ($$ % 15000)))}
cleanup() {
	if [ -n "${KEEP_TEST_OUTPUT:-}" ]; then echo "test logs kept at $OUT"; else rm -rf "$OUT"; fi
}
trap cleanup EXIT

echo "== netlink over ENet through the encrypted pipe"
(cd .. && make native >/dev/null 2>&1) || { echo "  FAIL shim build"; exit 1; }
$CC fake_core.c -o "$OUT/fake_libretro.so" -shared -fPIC -I../include -O0 -std=gnu99
$CC harness.c   -o "$OUT/harness"          -I../include -O0 -std=gnu99 -ldl
$CC fake_core.c -o "$OUT/gambatte_libretro.so" -shared -fPIC -I../include -O0 -std=gnu99 -DFAKE_DUAL
$CC -O2 -o "$OUT/rendezvous" ../../tools/rendezvous/rendezvous.c
SHIM=../../bin/native/netplay_shim.so

# One pair, in the current network namespace or (with NETEM) a fresh one
# whose loopback netem shapes - unshare -rn, no privileges needed.
cat > "$OUT/pair.sh" <<'EOF'
#!/bin/sh
if [ -n "${NETEM:-}" ]; then
	ip link set lo up || exit 3
	tc qdisc add dev lo root netem $NETEM || exit 3
	# NETEM_LATER: the link changes mid-session, NETEM_AT seconds in.
	[ -n "${NETEM_LATER:-}" ] && ( sleep "${NETEM_AT:-10}"; tc qdisc change dev lo root netem $NETEM_LATER ) &
	# NETEM_OUTAGE_MS: everything lost for that long, 2 s after the host
	# connects - a burst no number of redundant copies covers.
	[ -n "${NETEM_OUTAGE_MS:-}" ] && (
		t=300; until grep -q 'connected over ENet' "$P_OUT/$P_LABEL-host.log" 2>/dev/null || [ $t -le 0 ]; do sleep 0.1; t=$((t - 1)); done
		sleep 2; tc qdisc change dev lo root netem loss 100%
		sleep "$(awk "BEGIN {print $NETEM_OUTAGE_MS / 1000}")"; tc qdisc change dev lo root netem $NETEM ) &
fi
printf 'role=host\nport=%s\nmode=%s\ninput_delay=8\ntransport=enet\ninet_passkey=UDLRABXY\ninet_room=4821\n' \
	"$P_PORT" "${P_MODE:-netplay}" > "$P_OUT/$P_LABEL-host.session"
printf 'role=client\nport=%s\nmode=%s\ninput_delay=8\ntransport=enet\ninet_passkey=%s\ninet_room=4821\ninet_peer=127.0.0.1:%s\n' \
	"$P_PORT" "${P_MODE:-netplay}" "$P_KEY" "$P_PORT" > "$P_OUT/$P_LABEL-client.session"
# P_AUTO: the delay is measured, the session's value a floor - as the app writes it.
[ -n "${P_AUTO:-}" ] && printf 'input_delay=5\ninput_delay_auto=1\n' | tee -a "$P_OUT/$P_LABEL-host.session" >> "$P_OUT/$P_LABEL-client.session"
# P_EXTRA: more session lines for both; P_CORE: another core than the fake one.
[ -n "${P_EXTRA:-}" ] && printf '%b' "$P_EXTRA" | tee -a "$P_OUT/$P_LABEL-host.session" >> "$P_OUT/$P_LABEL-client.session"
env $P_ENV ${P_HOST_ENV:-} HARNESS_BUTTONS=17 NETPLAY_REAL_CORE="$P_OUT/${P_CORE:-fake_libretro.so}" NETPLAY_SESSION="$P_OUT/$P_LABEL-host.session" \
	"$P_OUT/harness" "$P_SHIM" "$P_FRAMES" "$P_FRAME_MS" > "$P_OUT/$P_LABEL-host.log" 2>&1 &
h=$!
sleep 0.5
env $P_ENV HARNESS_BUTTONS=34 NETPLAY_REAL_CORE="$P_OUT/${P_CORE:-fake_libretro.so}" NETPLAY_SESSION="$P_OUT/$P_LABEL-client.session" \
	"$P_OUT/harness" "$P_SHIM" "$P_FRAMES" "$P_FRAME_MS" > "$P_OUT/$P_LABEL-client.log" 2>&1 &
c=$!
wait $h; wait $c
EOF

pair() { # <label> <guest passkey> <frames> [netem spec]
	# Each pair counts passkey attempts in its own directory (P_STATE: share one).
	mkdir -p "${P_STATE:-$OUT/$1.state}"
	NETPLAY_INET_STATE_DIR="${P_STATE:-$OUT/$1.state}" P_LABEL=$1 P_KEY=$2 P_FRAMES=$3 P_OUT=$OUT P_SHIM=$SHIM P_PORT=$PORT P_FRAME_MS=$FRAME_MS \
	NETEM=${4:-} ${4:+unshare -rn} sh "$OUT/pair.sh"
	PORT=$((PORT + 2))
}
export P_LABEL P_KEY P_FRAMES P_OUT P_SHIM P_PORT P_FRAME_MS NETEM NETEM_OUTAGE_MS P_MODE P_ENV P_HOST_ENV NETEM_LATER NETEM_AT P_AUTO P_EXTRA P_CORE

fail=0
say() { if [ "$1" -eq 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fail=1; fi; }

pair good UDLRABXY "$FRAMES"
grep -q '\[inet\] connected over ENet' "$OUT/good-host.log" && grep -q '\[inet\] connected over ENet' "$OUT/good-client.log"
say $? "both sides pair through the pipe and connect over ENet"
grep -q 'transport=enet' "$OUT/good-client.log"; say $? "the session asked for transport=enet"
ports=$(grep -l "core:ports p0=17 p1=34" "$OUT/good-host.log" "$OUT/good-client.log" | wc -l)
[ "$ports" -eq 2 ]; say $? "each side's buttons reach the other (p0=17 p1=34 on both)"
frames=$(sed -n 's/.*session totals: \([0-9]*\) frames.*/\1/p' "$OUT/good-host.log" | tail -1)
[ "${frames:-0}" -ge $((FRAMES * 3 / 4)) ]; say $? "the session ran ${frames:-0} of $FRAMES frames"
! grep -q DESYNC "$OUT/good-host.log" "$OUT/good-client.log"; say $? "no desync"
grep -q 'in sync at frame\|consoles agree\|checkpoint promoted' "$OUT/good-client.log"; say $? "the state checks agreed"
dg=$(sed -n 's/.*datagrams \([0-9]*\) out, \([0-9]*\) in.*/\1 \2/p' "$OUT/good-client.log" | head -1)
[ -n "$dg" ] && [ "${dg% *}" -gt 100 ] && [ "${dg#* }" -gt 100 ]
say $? "inputs crossed as sealed datagrams outside ENet ($dg out/in on the guest)"
grep -q 'rtt: probes answered by datagram' "$OUT/good-host.log" && grep -q 'rtt: probes answered by datagram' "$OUT/good-client.log"
say $? "round trips are measured by datagram too, not only behind the stream"

# Through the rendezvous server instead of a fixed address: both register
# room 4821 with their candidates and are introduced; a third device asking
# for the room afterwards finds it gone (one guest per registration).
RPORT=$((PORT + 500))
"$OUT/rendezvous" -p $RPORT > "$OUT/rendezvous.log" 2>&1 &
RPID=$!
sleep 0.3
P_EXTRA="inet_rendezvous=127.0.0.1:$RPORT\ninet_purpose=game\n" pair rdv UDLRABXY 600
P_EXTRA=
grep -q 'rendezvous: room 4821/game held' "$OUT/rdv-host.log" && grep -q 'introduced' "$OUT/rendezvous.log" &&
	grep -q 'connected over ENet' "$OUT/rdv-client.log" && grep -q "core:ports p0=17 p1=34" "$OUT/rdv-client.log"
say $? "paired through the rendezvous server and played ($(grep -c 'pairing with' "$OUT/rdv-client.log") candidate(s) tried)"
late=$(printf 'NETPLAY-RDV 1\nJOIN 4821 game\nCAND 10.0.0.9 1\nEND\n' | timeout 3 nc -q 2 127.0.0.1 $RPORT 2>/dev/null || true)
case "$late" in *"ERR noroom"*) r=0 ;; *) r=1 ;; esac
say $r "a later join of the same room finds no host waiting (${late:-no answer})"
# A join must not free the room: right after an introduction another device
# registering the same number is refused, and the host can still come back.
# rdv <request> [seconds to stay connected]: nc half-closes when its input
# ends, and the server drops a host whose connection closes.
rdv() { { printf 'NETPLAY-RDV 1\n%s\nCAND 10.0.0.9 1\nEND\n' "$1"; sleep "${2:-0}"; } | timeout 3 nc -q 1 127.0.0.1 $RPORT 2>/dev/null || true; }
( rdv "HOST 5150 game tokenA" 2 > "$OUT/lease-host.txt" ) &
lease_host=$!
sleep 0.3
rdv "JOIN 5150 game" > /dev/null
thief=$(rdv "HOST 5150 game tokenB")
owner=$(rdv "HOST 5150 game tokenA")
wait $lease_host
case "$thief/$owner" in *"ERR taken"*/*"OK waiting"*) r=0 ;; *) r=1 ;; esac
say $r "after an introduction the room stays its host's (other token: ${thief:-nothing}; host: ${owner:-nothing})"
# CHECK: whether a host waits in a room, before a guest joins - changing
# nothing, so the join after it is still introduced.
check() { printf 'NETPLAY-RDV 1\nCHECK %s game\nEND\n' "$1" | timeout 3 nc -q 1 127.0.0.1 $RPORT 2>/dev/null || true; }
( rdv "HOST 5152 game tokenC" 5 > "$OUT/check-host.txt" ) &
check_host=$!
sleep 0.3
there=$(check 5152) none=$(check 9999) after=$(rdv "JOIN 5152 game")
wait $check_host
case "$there/$none/$after" in OK*/*"ERR noroom"*/PEER*) r=0 ;; *) r=1 ;; esac
say $r "CHECK finds a waiting host (${there:-nothing}) and no room (${none:-nothing}); the join after it is introduced (${after%% END*})"
kill $RPID 2>/dev/null || true

# The same through the Cloudflare Worker version, run locally by wrangler
# (tools/rendezvous/worker; skipped until its npm install has been done).
WDIR=../../tools/rendezvous/worker
if [ -x "$WDIR/node_modules/.bin/wrangler" ]; then
	WPORT=$((PORT + 600))
	(cd "$WDIR" && exec node_modules/.bin/wrangler dev --port $WPORT --ip 127.0.0.1) > "$OUT/worker.log" 2>&1 &
	WPID=$!
	for i in $(seq 60); do curl -s "http://127.0.0.1:$WPORT/" >/dev/null 2>&1 && break; sleep 0.5; done
	P_EXTRA="inet_rendezvous=http://127.0.0.1:$WPORT\ninet_purpose=game\n" pair worker UDLRABXY 600
	P_EXTRA=
	grep -q 'connected over ENet' "$OUT/worker-client.log" && grep -q "core:ports p0=17 p1=34" "$OUT/worker-client.log"
	say $? "paired through the Worker rendezvous (HTTP) and played"
	wrdv() { printf 'NETPLAY-RDV 1\n%s\nCAND 10.0.0.9 1\nEND\n' "$1" | curl -s -m "${2:-3}" --data-binary @- "http://127.0.0.1:$WPORT/v1/rdv" || true; }
	first=$(wrdv "HOST 5150 game tokenA")   # a new registration: WAIT at once
	( wrdv "HOST 5150 game tokenA" 30 > "$OUT/wlease-host.txt" ) &
	wlease_host=$!
	sleep 1
	wrdv "JOIN 5150 game" > /dev/null
	wait $wlease_host
	thief=$(wrdv "HOST 5150 game tokenB")
	case "$first/$(cat "$OUT/wlease-host.txt")/$thief" in WAIT*/PEER*/*"ERR taken"*) r=0 ;; *) r=1 ;; esac
	say $r "Worker: after an introduction the room stays its host's (other token: ${thief:-nothing})"
	wcheck() { printf 'NETPLAY-RDV 1\nCHECK %s game\nEND\n' "$1" | curl -s -m 3 --data-binary @- "http://127.0.0.1:$WPORT/v1/rdv" || true; }
	wrdv "HOST 5153 game tokenD" > /dev/null   # registered (WAIT at once)
	( wrdv "HOST 5153 game tokenD" 30 > "$OUT/wcheck-host.txt" ) &
	wcheck_host=$!
	sleep 1
	there=$(wcheck 5153) none=$(wcheck 9998) after=$(wrdv "JOIN 5153 game")
	wait $wcheck_host
	case "$there/$none/$after" in OK*/*"ERR noroom"*/PEER*) r=0 ;; *) r=1 ;; esac
	say $r "Worker: CHECK finds a waiting host (${there:-nothing}) and no room (${none:-nothing}); the join after it is introduced"
	# wrangler's runtime (workerd) is its child and outlives it otherwise.
	for c in $(ps -eo pid,ppid | awk -v p=$WPID '$2==p {print $1}'); do kill $c 2>/dev/null || true; done
	kill $WPID 2>/dev/null || true

	# TURN logins: one per host, made ahead (Metered stand-in: metered_mock.py),
	# never the same one twice, each made to expire, and only for a room
	# registered under the asker's token. (6 asks a minute per address.)
	MPORT=$((PORT + 700)) WPORT=$((PORT + 701))
	python3 -I metered_mock.py $MPORT s3cret "$OUT/metered.log" & MPID=$!
	(cd "$WDIR" && exec node_modules/.bin/wrangler dev --port $WPORT --ip 127.0.0.1 --var METERED_APP:x \
		--var METERED_SECRET:s3cret --var METERED_BASE:http://127.0.0.1:$MPORT --var TURN_READY_S:0) > "$OUT/worker-turn.log" 2>&1 &
	WPID=$!
	for i in $(seq 60); do curl -s "http://127.0.0.1:$WPORT/" >/dev/null 2>&1 && break; sleep 0.5; done
	wturn() { printf 'TURN %s\n' "$1" | curl -s -m 5 --data-binary @- "http://127.0.0.1:$WPORT/v1/turn" || true; }
	wrdv "HOST 6100 game tokenA" > /dev/null
	stranger=$(wturn "6200 game tokenA")
	wrongtoken=$(wturn "6100 game tokenB")
	case "$stranger/$wrongtoken" in *"ERR noroom"*/*"ERR noroom"*) r=0 ;; *) r=1 ;; esac
	say $r "TURN: no login without a room registered under the token (${stranger:-nothing}; ${wrongtoken:-nothing})"
	logins=""
	for i in 1 2 3 4; do
		[ "$(wrdv "HOST 610$i game tok$i")" = WAIT ] || echo "  (room 610$i did not register at once)"
		l=$(wturn "610$i game tok$i")
		case "$l" in TURN*) logins="$logins$(echo "$l" | cut -d' ' -f4)
" ;; esac
		sleep 0.5
	done
	got=$(printf '%s' "$logins" | grep -c .)
	uniq=$(printf '%s' "$logins" | sort -u | grep -c .)
	expiring=$(grep -c 'expiry 21600' "$OUT/metered.log" 2>/dev/null)
	[ "$got" -ge 3 ] && [ "$uniq" -eq "$got" ] && [ "$expiring" -ge "$got" ]
	say $? "TURN: each host gets a login of its own ($got handed out, $uniq different, $expiring made to expire)"
	for c in $(ps -eo pid,ppid | awk -v p=$WPID '$2==p {print $1}'); do kill $c 2>/dev/null || true; done
	kill $WPID $MPID 2>/dev/null || true
else
	echo "  skip the Worker rendezvous (npm install in tools/rendezvous/worker)"
fi

count() { tr -cd "$1" < "$2" 2>/dev/null | wc -c; }
good_file=$(ls "$OUT"/good.state/netplay-inet-attempts-* 2>/dev/null | head -1)
[ -n "$good_file" ] && [ "$(count a "$good_file")" -eq "$(count e "$good_file")" ] && [ "$(count e "$good_file")" -ge 1 ]
say $? "a guest that knew the passkey cost no attempts ($(cat "$good_file" 2>/dev/null))"

# A wrong guest keeps trying - netlink pairs again after each refusal. The
# host answers five HELLOs in all, not five per pairing: the count used to
# start again with every pairing, so guesses never ran out (2026-11-21).
pair wrong UDLRABXX 300
grep -q 'passkey refused' "$OUT/wrong-client.log"; say $? "a wrong passkey is refused"
! grep -q 'connected over ENet' "$OUT/wrong-host.log" "$OUT/wrong-client.log"; say $? "and nothing connects"
wrong_file=$(ls "$OUT"/wrong.state/netplay-inet-attempts-* 2>/dev/null | head -1)
refused=$(grep -c 'passkey refused' "$OUT/wrong-client.log")
[ "$refused" -le 5 ] && [ -n "$wrong_file" ] && [ "$(count a "$wrong_file")" -eq 5 ] && [ "$(count e "$wrong_file")" -eq 0 ]
say $? "the host answered 5 wrong attempts and no more ($refused refusals seen by the guest)"
# The room stays locked for a host process started later (the game after the
# broker, or a relaunch), even against the right passkey.
P_STATE="$OUT/wrong.state" pair relaunch UDLRABXY 300
grep -q 'room 4821 is locked: 5 passkey attempts failed' "$OUT/relaunch-host.log" &&
	! grep -q 'connected over ENet' "$OUT/relaunch-host.log" "$OUT/relaunch-client.log"
say $? "a later host process keeps the room locked"

# Both directions full of small frames at once: each side's core puts 3000
# link packets on the stream in one frame and waits there for the other's.
# The bridge used to block writing into netlink's stream while netlink's
# worker blocked writing into it the other way - a deadlock that only a 5 s
# write timeout broke, dropping the session (cellular, 2026-11-17).
P_MODE=link P_ENV="FAKE_CORE_BURST=3000 FAKE_CORE_BURST_WAIT=1" pair flood UDLRABXY 200
P_MODE= P_ENV=
done_both=$(grep -l "core:burst_wait_done got=3000" "$OUT/flood-host.log" "$OUT/flood-client.log" | wc -l)
[ "$done_both" -eq 2 ] && ! grep -q "peer lost: \(silence timeout\|input resend failed\|protocol send failed\)" "$OUT/flood-host.log" "$OUT/flood-client.log"
say $? "3000 packets each way at once all arrive, with no stalled-write drop"

# Burst loss, the shape cellular showed: netem's Gilbert model, ~10% lost in
# runs of ~11 packets, plus 40 ms each way. Bursts longer than the 8 entries
# each input datagram carries must come back by datagram request, without
# waiting on ENet's retransmission. The random bursts alone outlast the 8
# copies only some runs, so a 200 ms outage 2 s after connect makes sure.
SPEC="loss gemodel 1% 9% 100% 0% delay 40ms 5ms"
if command -v unshare >/dev/null && \
   unshare -rn sh -c 'ip link set lo up && tc qdisc add dev lo root netem loss 0% && tc qdisc del dev lo root' 2>/dev/null; then
	NETEM_OUTAGE_MS=200; pair burst UDLRABXY "$FRAMES" "$SPEC"; NETEM_OUTAGE_MS=
	frames=$(sed -n 's/.*session totals: \([0-9]*\) frames.*/\1/p' "$OUT/burst-host.log" | tail -1)
	hstalled=$(sed -n 's/.*session totals: [0-9]* frames, stalled \([0-9]*\).*/\1/p' "$OUT/burst-host.log" | tail -1)
	# Counted from connect: a burst can swallow the first ENet connect, which
	# then waits out its 10 s and pairs again (about 1 run in 12, on every
	# build since 2026-11-17), and the harness's fixed frames run on without
	# a session meanwhile. What matters is that once connected the host
	# played 3 of every 4 frames without a stall, and stayed in sync.
	played=$(( ${frames:-0} + ${hstalled:-0} ))
	[ "${frames:-0}" -ge $((FRAMES / 4)) ] && [ $(( ${frames:-0} * 4 )) -ge $(( played * 3 )) ] &&
		! grep -q DESYNC "$OUT/burst-host.log" "$OUT/burst-client.log"
	say $? "under burst loss the session runs in sync (${frames:-0} of $played frames after connect without a stall; $(grep -c 'ENet did not connect' "$OUT/burst-host.log" "$OUT/burst-client.log" | awk -F: '{t+=$NF} END {print t+0}') late connect(s))"
	resent=$(cat "$OUT/burst-host.log" "$OUT/burst-client.log" | grep -c 'by datagram on request')
	reqs=$(cat "$OUT/burst-host.log" "$OUT/burst-client.log" | grep -c 'requested missing input')
	stalled=$(sed -n 's/.*session totals: [0-9]* frames, stalled \([0-9]*\).*/\1/p' "$OUT/burst-host.log" "$OUT/burst-client.log" | awk '{t+=$1} END {print t+0}')
	# The outage needs the session still running 2 s after connect, which a
	# session cut short by a late connect may not be.
	if [ "$played" -ge $((FRAMES / 2)) ]; then
		[ "$resent" -gt 0 ]; say $? "lost inputs came back by datagram ($reqs requests, $resent datagram answers, $stalled frames stalled)"
	else
		echo "  skip lost inputs by datagram: a late connect left $played frames ($reqs requests, $resent datagram answers)"
	fi

	# Control does not wait behind a state transfer: the host's frontend
	# stalls (a menu) while its first state crawls over a slow link, and the
	# guest hears of the pause before the state has all arrived.
	P_ENV="FAKE_STATE_PAD=400000 FAKE_STATE_NOISE=1" P_HOST_ENV="HARNESS_STALL_AT=120 HARNESS_STALL_MS=1500" \
		pair overtake UDLRABXY 600 "rate 2mbit delay 20ms"
	P_ENV= P_HOST_ENV=
	# (unanchored: the bridge thread's "[inet] " can start the same line)
	at() { sed -n "s/.*\[netlink +\([0-9]*\)ms\] $1.*/\1/p" "$OUT/overtake-client.log" | head -1; }
	paused=$(at "peer paused") statein=$(at "state in:")
	[ -n "$paused" ] && [ -n "$statein" ] && [ $((statein - paused)) -ge 200 ] &&
		! grep -q DESYNC "$OUT/overtake-host.log" "$OUT/overtake-client.log"
	say $? "a pause overtakes a state transfer in progress (guest: paused at ${paused:-never} ms, state in at ${statein:-never} ms)"

	# The internet delay rule: chosen at the handshake from the 90th
	# percentile of a dozen round trips, then changed during play at a frame
	# both sides agree in advance - no resync, no state load. Lowered (150 ms
	# each way, then 10 ms after 8 s) and raised (10 ms, then 150 ms: the
	# frames a rise leaves unscheduled play neutral on both): both sides must
	# log the same switch, and the session stays in sync with no resync.
	for dir in lower raise; do
		if [ $dir = lower ]; then first="delay 150ms" later="delay 10ms"; else first="delay 10ms" later="delay 150ms"; fi
		P_AUTO=1 NETEM_LATER="$later" NETEM_AT=8 P_ENV="NETPLAY_DELAY_ADAPT_MS=3000" \
			pair adapt-$dir UDLRABXY 4500 "$first"
		P_AUTO= NETEM_LATER= P_ENV=
		if [ $dir = lower ]; then
			grep -q 'internet: from p90' "$OUT/adapt-$dir-host.log"; say $? "the handshake sized the delay from the 90th percentile"
		fi
		hs=$(sed -n 's/.*input delay \([0-9]*\) -> \([0-9]*\) at frame \([0-9]*\).*/\1 \2 \3/p' "$OUT/adapt-$dir-host.log" | head -1)
		gs=$(sed -n 's/.*input delay \([0-9]*\) -> \([0-9]*\) at frame \([0-9]*\).*/\1 \2 \3/p' "$OUT/adapt-$dir-client.log" | head -1)
		from=$(echo "$hs" | cut -d' ' -f1) to=$(echo "$hs" | cut -d' ' -f2)
		moved=1
		if [ -n "$hs" ]; then
			if [ $dir = lower ]; then [ "$to" -lt "$from" ] && moved=0
			else [ "$to" -gt "$from" ] && moved=0; fi
		fi
		[ -n "$hs" ] && [ "$hs" = "$gs" ] && [ $moved -eq 0 ]
		say $? "shared screen, link $dir: both switched delay at the same frame (${hs:-no switch}; guest ${gs:-none})"
		resyncs=$(grep -c 'authoritative resync [2-9]' "$OUT/adapt-$dir-host.log")
		! grep -q DESYNC "$OUT/adapt-$dir-host.log" "$OUT/adapt-$dir-client.log" && [ "$resyncs" -eq 0 ] &&
			grep -q "pacing:.*delay ${to:-x}\$" "$OUT/adapt-$dir-client.log"
		say $? "and kept playing in sync at delay ${to:-?} with no resync ($resyncs)"
	done

	# Paired cores have no resync: they switch delay at a frame both agree in
	# advance. Lowered (150 ms each way, then 10 ms) and raised (10 ms, then
	# 150 ms - the frames a rise leaves unscheduled play neutral on both):
	# each side must log the same switch frame and the consoles stay agreed.
	for dir in lower raise; do
		if [ $dir = lower ]; then first="delay 150ms" later="delay 10ms"; else first="delay 10ms" later="delay 150ms"; fi
		P_AUTO=1 P_MODE=link P_CORE=gambatte_libretro.so P_EXTRA='instanced_gambatte=1\n' \
		NETEM_LATER="$later" NETEM_AT=8 \
		P_ENV="NETPLAY_DELAY_ADAPT_MS=3000 FAKE_CORE_NAME=Gambatte FAKE_CORE_NO_NETPACKET=1 HARNESS_EXPECT_CORE_NAME=Gambatte" \
			pair paired-$dir UDLRABXY 4500 "$first"
		P_AUTO= P_MODE= P_CORE= P_EXTRA= NETEM_LATER= P_ENV=
		hs=$(sed -n 's/.*input delay \([0-9]*\) -> \([0-9]*\) at frame \([0-9]*\).*/\1 \2 \3/p' "$OUT/paired-$dir-host.log" | head -1)
		gs=$(sed -n 's/.*input delay \([0-9]*\) -> \([0-9]*\) at frame \([0-9]*\).*/\1 \2 \3/p' "$OUT/paired-$dir-client.log" | head -1)
		from=$(echo "$hs" | cut -d' ' -f1) to=$(echo "$hs" | cut -d' ' -f2)
		moved=1
		if [ -n "$hs" ]; then
			if [ $dir = lower ]; then [ "$to" -lt "$from" ] && moved=0
			else [ "$to" -gt "$from" ] && moved=0; fi
		fi
		[ -n "$hs" ] && [ "$hs" = "$gs" ] && [ $moved -eq 0 ]
		say $? "paired cores, link $dir: both switched delay at the same frame (${hs:-no switch}; guest ${gs:-none})"
		agreed=$(grep -c "paired consoles agree" "$OUT/paired-$dir-client.log")
		! grep -q "PAIRED DESYNC" "$OUT/paired-$dir-host.log" "$OUT/paired-$dir-client.log" && [ "$agreed" -gt 5 ]
		say $? "and the consoles stayed agreed ($agreed checks)"
	done
else
	echo "  SKIP burst loss and delay changes: unshare/netem unavailable"
fi

if [ $fail -ne 0 ]; then
	for f in "$OUT"/good-*.log; do echo "--- $f"; grep -E '\[inet\]|netlink|DESYNC' "$f" | head -20; done
fi
[ $fail -eq 0 ] && echo PASS || echo FAIL
exit $fail
