#!/bin/sh
# The encrypted datagram pipe (shim/pipe.c): the unit test in memory, then two
# processes pairing over UDP on loopback - the right passkey, a wrong one, and
# a host that runs out of attempts.
set -e
cd "$(dirname "$0")"

CC="${CC:-cc}"
OUT=$(mktemp -d)
trap 'kill $(jobs -p) 2>/dev/null || true; rm -rf "$OUT"; exit $fail' EXIT
fail=0

echo "== encrypted datagram pipe"
# Monocypher alone without sanitizers: its tables take minutes under UBSan.
$CC -O2 -c -o "$OUT/monocypher.o" ../vendor/monocypher/monocypher.c
SAN="-fsanitize=address,undefined"
$CC -O1 -g -Wall -Wextra -Wno-unused-parameter -std=gnu99 $SAN -o "$OUT/pipe_test" pipe_test.c ../pipe.c "$OUT/monocypher.o"
$CC -O1 -g -Wall -Wextra -Wno-unused-parameter -std=gnu99 $SAN -o "$OUT/pipecheck" pipecheck.c ../pipe.c "$OUT/monocypher.o"
# Its own exit status matters: piped straight into sed, a crash read as a pass.
set +e
"$OUT/pipe_test" > "$OUT/unit.log" 2>&1; unit=$?
set -e
sed '1d;$d' "$OUT/unit.log"
[ $unit -eq 0 ] || { echo "  FAIL unit test exited $unit"; fail=1; }

say() { if [ "$1" -eq 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fail=1; fi; }
PORT=$((47000 + $$ % 1000))

"$OUT/pipecheck" host $PORT XYABUDLR 4821 10 > "$OUT/host.log" 2>&1 &
sleep 0.3
"$OUT/pipecheck" guest 127.0.0.1 $PORT XYABUDLR 4821 50 > "$OUT/guest.log" 2>&1; rc=$?
wait $! 2>/dev/null; hrc=$?
[ $rc -eq 0 ] && [ $hrc -eq 0 ] && grep -q '50/50 echoes' "$OUT/guest.log"
say $? "two processes pair over UDP and echo 50 sealed pings ($(sed -n 's/^guest: //p' "$OUT/guest.log" | tail -1))"
fh=$(sed -n 's/.*fingerprint \(..\)$/\1/p' "$OUT/host.log")
fg=$(sed -n 's/.*fingerprint \(..\)$/\1/p' "$OUT/guest.log")
[ -n "$fh" ] && [ "$fh" = "$fg" ]; say $? "both show fingerprint $fh"

PORT=$((PORT + 1))
"$OUT/pipecheck" host $PORT XYABUDLR 4821 10 > "$OUT/host.log" 2>&1 &
hpid=$!
sleep 0.3
set +e
"$OUT/pipecheck" guest 127.0.0.1 $PORT XYABUDLY 4821 5 > "$OUT/guest.log" 2>&1; rc=$?
[ $rc -eq 3 ]; say $? "one press wrong: the guest is told the passkey was refused"
"$OUT/pipecheck" guest 127.0.0.1 $PORT XYABUDLR 4821 5 > "$OUT/guest.log" 2>&1; rc=$?
[ $rc -eq 0 ]; say $? "then the right passkey pairs with the same host"
wait $hpid 2>/dev/null
grep -q 'paired on attempt 2' "$OUT/host.log"; say $? "the host counted it as attempt 2"

PORT=$((PORT + 1))
"$OUT/pipecheck" host $PORT AAAABBBB 1234 10 > "$OUT/host.log" 2>&1 &
hpid=$!
sleep 0.3
for i in 1 2 3 4 5; do "$OUT/pipecheck" guest 127.0.0.1 $PORT AAAABBBX 1234 1 >/dev/null 2>&1; done
"$OUT/pipecheck" guest 127.0.0.1 $PORT AAAABBBB 1234 1 > "$OUT/guest.log" 2>&1; rc=$?
wait $hpid 2>/dev/null; hrc=$?
[ $rc -eq 2 ] && [ $hrc -eq 4 ]; say $? "after 5 wrong guesses the host locks the room and stops answering"
set -e

[ $fail -eq 0 ] && echo PASS || echo FAIL
exit $fail
