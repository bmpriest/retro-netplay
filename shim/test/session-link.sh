#!/bin/sh
# The session link (app/sessionlink.c): two daemons standing in for the
# host's broker and the guest's agent, over loopback - plain ENet as on a
# LAN, and sealed by the pipe as over the internet.
#
#   ./session-link.sh
#
# Checks, each way: both see the other's nickname, route and round trip; an
# invitation is received and its answer comes back; with no link, requests
# say so (the old datagrams' cue); a guest that vanishes is seen as lost and
# its return as connected, and one lost past a limit is dropped; the host's end
# reaches the guest. Sealed only: an arming exchange on the same room is told
# apart from a link.

set -u
cd "$(dirname "$0")"

CC="${CC:-cc}"
OUT=$(mktemp -d)
PORT=${PORT:-$((47000 + ($$ % 10000)))}
cleanup() {
	kill $(jobs -p) 2>/dev/null || true
	if [ -n "${KEEP_TEST_OUTPUT:-}" ]; then echo "test logs kept at $OUT"; else rm -rf "$OUT"; fi
}
trap cleanup EXIT

echo "== session link"
E=../vendor/enet
$CC -O1 -g -std=gnu99 -I.. -I../include -I$E/include link_daemon.c ../../app/sessionlink.c ../../app/linkreq.c ../inet.c ../turn.c \
	../pipe.c ../enet_unix.c ../vendor/monocypher/monocypher.c $E/callbacks.c $E/compress.c $E/host.c \
	$E/list.c $E/packet.c $E/peer.c $E/protocol.c -o "$OUT/link_daemon" -lpthread -ldl || { echo "  FAIL build"; exit 1; }
L=$OUT/link_daemon

fail=0
say() { if [ "$1" -eq 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fail=1; fi; }
field() { sed -n "s/^$2=//p" "$1" 2>/dev/null; }
# until <seconds> <command...>: true once the command succeeds
until_ok() { t=$(( $1 * 10 )); shift; while [ $t -gt 0 ]; do "$@" && return 0; sleep 0.1; t=$((t - 1)); done; return 1; }
linked() { [ "$(field "$1/link.status" link)" = "$2" ]; }

for mode in plain sealed; do
	H=$OUT/$mode-host G=$OUT/$mode-guest
	mkdir -p "$H" "$G"
	route=direct; [ $mode = plain ] && route=lan

	"$L" host $mode "$H" Ann $PORT 2> "$H.log" & hpid=$!
	until_ok 3 linked "$H" waiting
	r=$("$L" request "$H" 'INVITE\tGBA\tGBA/x.gba\tgpsp')
	[ "$r" = NOLINK ]; say $? "$mode: with no link an invitation is refused as NOLINK (the old datagrams' cue)"

	"$L" guest $mode "$G" Bea $PORT 2> "$G.log" & gpid=$!
	until_ok 15 linked "$H" connected && until_ok 5 linked "$G" connected
	say $? "$mode: both sides connected"
	sleep 1.2   # a status rewrite, with ENet's round trip in it
	[ "$(field "$H/link.status" peer_nick)" = Bea ] && [ "$(field "$G/link.status" peer_nick)" = Ann ] &&
		[ "$(field "$H/link.status" route)" = $route ] && [ "$(field "$G/link.status" route)" = $route ] &&
		[ -n "$(field "$G/link.status" rtt_ms)" ]
	say $? "$mode: each knows the other's nickname and route (host sees $(field "$H/link.status" peer_nick) $(field "$H/link.status" route), guest sees $(field "$G/link.status" peer_nick) $(field "$G/link.status" route) $(field "$G/link.status" rtt_ms) ms)"
	hf=$(field "$H/link.status" peer_features) gf=$(field "$G/link.status" peer_features)
	[ -n "$hf" ] && [ "$hf" != 0 ] && [ "$hf" = "$gf" ]
	say $? "$mode: each knows the other's netplay features from its HELLO (host sees $hf, guest sees $gf)"

	r=$("$L" request "$G" 'INVITE\tGBA (gpSP)\tGBA (gpSP)/My Game.gba\tgpsp')
	nonce=$(printf '%s' "$r" | cut -f2)
	case "$r" in GOT*) grep -q "^$nonce GBA (gpSP) GBA (gpSP)/My Game.gba gpsp Bea$" "$H/invites" 2>/dev/null; r2=$? ;; *) r2=1 ;; esac
	say $r2 "$mode: the guest's invitation reached the host (${r:-no answer})"
	"$L" request "$H" "RESULT\\t$nonce\\tdeclined" > /dev/null
	until_ok 3 grep -q "^result=declined" "$G/invite-result"
	[ $? -eq 0 ] && [ "$(field "$G/invite-result" nonce)" = "$nonce" ] && [ "$(field "$G/invite-result" nick)" = Ann ]
	say $? "$mode: and its answer came back to the guest (declined, from Ann)"
	r=$("$L" request "$H" 'INVITE\tMD\tMD/Sonic.md\tpicodrive')
	case "$r" in GOT*) r2=0 ;; *) r2=1 ;; esac
	[ $r2 -eq 0 ] && grep -q " MD/Sonic.md picodrive Ann$" "$G/invites" 2>/dev/null
	say $? "$mode: the host's invitation reached the guest"

	# The guest vanishes (no goodbye): ENet's timeout tells the host.
	kill -9 $gpid; wait $gpid 2>/dev/null
	until_ok 25 linked "$H" lost
	say $? "$mode: a guest that vanished is seen as lost"
	"$L" guest $mode "$G" Bea $PORT 2>> "$G.log" & gpid=$!
	until_ok 20 linked "$H" connected
	say $? "$mode: and its return as connected again"

	if [ $mode = sealed ]; then
		# The broker serves arming and the link on one room: an exchange that
		# does not open with the link's magic is not taken for a link.
		kill -9 $gpid; wait $gpid 2>/dev/null
		until_ok 25 linked "$H" lost
		"$L" arm sealed "$OUT/arm" Cy $PORT 2> "$OUT/arm.log"
		mkdir -p "$OUT/arm"
		grep -q "an arming connection, not a link" "$H.log" && [ "$(field "$H/link.status" peer_nick)" = Bea ]
		say $? "sealed: an arming exchange on the room is not taken for a link"
		"$L" guest $mode "$G" Bea $PORT 2>> "$G.log" & gpid=$!
		until_ok 20 linked "$H" connected
	fi

	if [ $mode = plain ]; then
		# A guest that ends its own session says so on its way out.
		r=$("$L" request "$G" LEAVE)
		until_ok 3 linked "$H" left
		[ $? -eq 0 ] && [ "$r" = OK ]
		say $? "plain: a guest that left is shown as left, not lost (${r:-no answer})"
		kill $gpid; wait $gpid 2>/dev/null
		"$L" guest $mode "$G" Bea $PORT 2>> "$G.log" & gpid=$!
		until_ok 20 linked "$H" connected
	fi
	r=$("$L" request "$H" END)
	until_ok 3 test -f "$G/ended"
	[ $? -eq 0 ] && [ "$r" = ENDED ]
	say $? "$mode: the host's end reached the guest (${r:-no answer})"
	until_ok 5 sh -c "! kill -0 $gpid 2>/dev/null"
	say $? "$mode: and the guest's daemon finished"
	kill $hpid 2>/dev/null; wait $hpid 2>/dev/null
	PORT=$((PORT + 3))
done

# TCP, as on a LAN now: a host with three guests (four players).
H=$OUT/tcp-host
mkdir -p "$H"
"$L" host tcp "$H" Ann $PORT 2> "$H.log" & hpid=$!
until_ok 3 linked "$H" waiting
gpids=""
for g in Bea Cy Dee; do
	mkdir -p "$OUT/tcp-$g"
	"$L" guest tcp "$OUT/tcp-$g" $g $PORT 2> "$OUT/tcp-$g.log" & gpids="$gpids $!"
done
eval "set -- $gpids"; bea=$1 cy=$2 dee=$3
until_ok 10 sh -c "[ \"\$(sed -n 's/^guest_count=//p' '$H/link.status')\" = 3 ]"
[ "$(field "$H/link.status" guest_count)" = 3 ] &&
	for g in 0 1 2; do [ "$(field "$H/link.status" guest_${g}_link)" = connected ] || exit 1; done &&
	[ "$(field "$H/link.status" guest_0_route)" = lan ]
say $? "tcp: the host lists three connected guests ($(sed -n 's/^guest_[0-9]_nick=//p' "$H/link.status" | tr '\n' ' '))"

# The player list: p1 the host, every guest in a seat of its own, and the
# same list on all four devices.
roster() { for n in 1 2 3 4; do printf '%s:%s ' "$(field "$1" player_${n}_nick)" "$(field "$1" player_${n}_state)"; done; }
until_ok 3 sh -c "for g in Bea Cy Dee; do grep -q '^players=4' '$OUT'/tcp-\$g/link.status || exit 1; done"
ok=0
want=$(roster "$H/link.status")
for g in Bea Cy Dee; do
	s=$OUT/tcp-$g/link.status
	[ "$(roster "$s")" = "$want" ] || ok=1
	you=$(field "$s" you)
	[ "$(field "$s" player_${you}_nick)" = $g ] || ok=1
done
[ "$(field "$H/link.status" player_1_nick)" = Ann ] && [ "$(field "$H/link.status" you)" = 1 ] || ok=1
[ "$(field "$H/link.status" player_2_ip)" = 127.0.0.1 ] || ok=1
say $ok "tcp: all four list the same players, p1 the host, each guest its own seat ($want)"
# Guests that were there when the third arrived heard the count change and
# sync again (the host decided the cores again for everyone).
changed_before=$(cat "$OUT"/tcp-*/changed 2>/dev/null | wc -l)
[ "$changed_before" -ge 1 ]
say $? "tcp: guests already in the session sync again as players arrive ($changed_before)"
r=$("$L" request "$H" CHANGED)
until_ok 3 sh -c "for g in Bea Cy Dee; do [ \$(cat '$OUT'/tcp-\$g/changed 2>/dev/null | wc -l) -ge 1 ] || exit 1; done"
[ $? -eq 0 ] && [ "$r" = OK ] && [ "$(cat "$OUT"/tcp-*/changed | wc -l)" -ge $((changed_before + 3)) ]
say $? "tcp: the host's CHANGED (an option in View Cores) makes every guest sync again"
p2=$(field "$H/link.status" player_2_nick); p3=$(field "$H/link.status" player_3_nick)
r=$("$L" request "$H" 'SEAT\t2\t3')
until_ok 3 sh -c "[ \"\$(sed -n 's/^you=//p' '$OUT/tcp-$p2/link.status')\" = 3 ] && [ \"\$(sed -n 's/^you=//p' '$OUT/tcp-$p3/link.status')\" = 2 ]"
[ $? -eq 0 ] && [ "$r" = OK ] && [ "$(field "$OUT/tcp-Dee/link.status" player_2_nick)" = "$p3" ]
say $? "tcp: the host swaps p2 and p3 ($p2 and $p3) and every guest hears it"
cyseat=$(field "$H/link.status" you >/dev/null; for n in 2 3 4; do [ "$(field "$H/link.status" player_${n}_nick)" = Cy ] && echo $n; done)

r=$("$L" request "$H" 'INVITE\tSFC\tSFC/Bomberman 2.zip\tsupafaust')
nonce=$(printf '%s' "$r" | cut -f2)
until_ok 3 sh -c "for g in Bea Cy Dee; do grep -q 'SFC/Bomberman 2.zip supafaust Ann\$' '$OUT'/tcp-\$g/invites 2>/dev/null || exit 1; done"
say $? "tcp: the host's invitation reached all three guests (${r%%	*})"
"$L" request "$OUT/tcp-Bea" "RESULT\\t$nonce\\taccepted" > /dev/null
"$L" request "$OUT/tcp-Cy" "RESULT\\t$nonce\\tdeclined" > /dev/null
"$L" request "$OUT/tcp-Dee" "RESULT\\t$nonce\\tmissing" > /dev/null
until_ok 3 sh -c "grep -q '^answers=.*Bea:accepted' '$H/invite-result' && grep -q 'Cy:declined' '$H/invite-result' && grep -q 'Dee:missing' '$H/invite-result'"
say $? "tcp: the host has all three answers ($(field "$H/invite-result" answers))"

r=$("$L" request "$OUT/tcp-Bea" 'INVITE\tGBA\tGBA/Kart.zip\tgpsp')
gnonce=$(printf '%s' "$r" | cut -f2)
until_ok 3 sh -c "grep -q 'GBA/Kart.zip gpsp Bea\$' '$H/invites' && grep -q 'GBA/Kart.zip gpsp Bea\$' '$OUT/tcp-Cy/invites' && grep -q 'GBA/Kart.zip gpsp Bea\$' '$OUT/tcp-Dee/invites'"
say $? "tcp: a guest's invitation reached the host and both other guests"
"$L" request "$OUT/tcp-Cy" "RESULT\\t$gnonce\\taccepted" > /dev/null
"$L" request "$H" "RESULT\\t$gnonce\\tbusy" > /dev/null
until_ok 3 sh -c "grep -q 'Cy:accepted' '$OUT/tcp-Bea/invite-result' && grep -q 'Ann:busy' '$OUT/tcp-Bea/invite-result'"
say $? "tcp: and the answers came back to it by name ($(field "$OUT/tcp-Bea/invite-result" answers))"

kill -9 $cy; wait $cy 2>/dev/null
until_ok 5 sh -c "grep -q '^guest_[0-9]_link=lost' '$H/link.status'"
[ $? -eq 0 ] && until_ok 3 sh -c "grep -q '^player_${cyseat}_state=lost' '$OUT/tcp-Bea/link.status'"
say $? "tcp: a guest that vanished is shown as lost, to the host and the other guests"
"$L" guest tcp "$OUT/tcp-Cy" Cy $PORT 2>> "$OUT/tcp-Cy.log" & cy=$!
until_ok 10 sh -c "! grep -q '^guest_[0-9]_link=lost' '$H/link.status'"
[ $? -eq 0 ] && [ "$(field "$H/link.status" guest_count)" = 3 ] &&
	[ "$(field "$H/link.status" player_${cyseat}_nick)" = Cy ] &&
	until_ok 3 sh -c "[ \"\$(sed -n 's/^you=//p' '$OUT/tcp-Cy/link.status')\" = $cyseat ]"
say $? "tcp: it links again into its own place and seat (still three guests, Cy p$cyseat)"
# Bea comes back while the host still holds her old stream (frozen, not
# closed): the new stream takes her record and seat, no second seat.
beaseat=$(for n in 2 3 4; do [ "$(field "$H/link.status" player_${n}_nick)" = Bea ] && echo $n; done)
kill -STOP $bea
mkdir -p "$OUT/tcp-Bea2"
"$L" guest tcp "$OUT/tcp-Bea2" Bea $PORT 2> "$OUT/tcp-Bea2.log" & bea2=$!
until_ok 5 sh -c "grep -q 'Bea came back' '$H.log'"
[ $? -eq 0 ] && [ "$(field "$H/link.status" guest_count)" = 3 ] &&
	[ "$(field "$H/link.status" player_${beaseat}_nick)" = Bea ] &&
	[ "$(field "$H/link.status" players)" = 4 ]
say $? "tcp: a guest back before its old link died keeps its one seat (Bea p$beaseat, still four players)"
kill -9 $bea 2>/dev/null; wait $bea 2>/dev/null; bea=$bea2
mkdir -p "$OUT/tcp-Eve"
"$L" guest tcp "$OUT/tcp-Eve" Eve $PORT 2> "$OUT/tcp-Eve.log" & eve=$!
sleep 2
grep -q "no room for another link" "$H.log" && [ "$(field "$H/link.status" guest_count)" = 3 ]
say $? "tcp: a fourth guest finds no room"
kill $eve 2>/dev/null; wait $eve 2>/dev/null

r=$("$L" request "$H" END)
until_ok 3 sh -c "for g in Bea2 Cy Dee; do test -f '$OUT'/tcp-\$g/ended || exit 1; done"
[ $? -eq 0 ] && [ "$r" = ENDED ]
say $? "tcp: the host's end reached all three and they all acknowledged (${r:-no answer})"
kill $hpid $bea $cy $dee 2>/dev/null; wait 2>/dev/null

# A guest lost for a while (a minute on devices, 2 s here) is dropped: it shows
# as left, so the app frees its place and the others play on without it. If it
# comes back, it takes its seat again and is told to sync, to be counted in.
PORT=$((PORT + 5))
H=$OUT/drop-host
mkdir -p "$H" "$OUT/drop-Bea" "$OUT/drop-Cy"
NETPLAY_LOST_DROP_MS=2000 "$L" host tcp "$H" Ann $PORT 2> "$H.log" & hpid=$!
until_ok 3 linked "$H" waiting
"$L" guest tcp "$OUT/drop-Bea" Bea $PORT 2> "$OUT/drop-Bea.log" & bea=$!
until_ok 10 linked "$H" connected
kill -9 $bea; wait $bea 2>/dev/null
until_ok 5 linked "$H" lost
sleep 3
[ "$(field "$H/link.status" link)" = lost ] && ! grep -q "Bea was lost" "$H.log"
say $? "drop: a pair's only guest stays lost, not dropped (nobody would play on)"
"$L" guest tcp "$OUT/drop-Bea" Bea $PORT 2>> "$OUT/drop-Bea.log" & bea=$!
until_ok 10 linked "$H" connected
"$L" guest tcp "$OUT/drop-Cy" Cy $PORT 2> "$OUT/drop-Cy.log" & cy=$!
until_ok 10 sh -c "[ \"\$(sed -n 's/^guest_count=//p' '$H/link.status')\" = 2 ]"
cyseat=$(for n in 2 3; do [ "$(field "$H/link.status" player_${n}_nick)" = Cy ] && echo $n; done)
kill -9 $cy; wait $cy 2>/dev/null
until_ok 5 sh -c "grep -q '^player_${cyseat}_state=lost' '$OUT/drop-Bea/link.status'"
lost=$?
sleep 1
[ $lost -eq 0 ] && ! grep -q "Cy was lost" "$H.log"
say $? "drop: a guest just lost is not dropped yet"
until_ok 5 sh -c "grep -q 'Cy was lost for [0-9]* s: dropped' '$H.log'"
[ $? -eq 0 ] && until_ok 3 sh -c "grep -q '^player_${cyseat}_state=left' '$OUT/drop-Bea/link.status'" &&
	[ "$(field "$H/link.status" player_${cyseat}_state)" = left ]
say $? "drop: lost past the limit, it is dropped and shown as left, to the host and the other guest"
"$L" guest tcp "$OUT/drop-Cy" Cy $PORT 2>> "$OUT/drop-Cy.log" & cy=$!
until_ok 10 sh -c "grep -q 'Cy linked again after being dropped' '$H.log'"
[ $? -eq 0 ] && until_ok 3 test -s "$OUT/drop-Cy/changed" &&
	until_ok 3 sh -c "[ \"\$(sed -n 's/^player_${cyseat}_state=//p' '$H/link.status')\" = connected ]"
say $? "drop: back again, it takes its seat (p$cyseat) and is told to sync, to be counted in"
kill $hpid $bea $cy 2>/dev/null; wait 2>/dev/null

if [ "$fail" -ne 0 ]; then
	for f in "$OUT"/*.log; do echo "--- $f"; tail -n 25 "$f"; done
fi
exit "$fail"
