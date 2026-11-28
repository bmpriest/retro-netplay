#!/bin/sh
# Fuzz the parsers that take bytes from the internet (shim/test/fuzz):
#   pipe  the encrypted pipe's receive side, before and after the handshake
#   turn  TURN answers and Data indications, STUN Binding answers
#   rdv   the rendezvous answer's PEER lines
# under AddressSanitizer and UndefinedBehaviorSanitizer. With clang, each
# runs libFuzzer for FUZZ_SECONDS (10) from its seeds; without, a mutation
# driver runs FUZZ_RUNS (200000) inputs. A crash or sanitizer report fails
# the run, and libFuzzer leaves the input as crash-* in the output dir.
#
#   ./fuzz.sh                 every target
#   FUZZ_SECONDS=600 ./fuzz.sh pipe     a long run of one
#   FUZZ_DRIVER=1 ./fuzz.sh              the driver even where clang is
set -u
cd "$(dirname "$0")/fuzz"
SECONDS_EACH=${FUZZ_SECONDS:-10}
RUNS=${FUZZ_RUNS:-200000}
TARGETS=${*:-pipe turn rdv}
OUT=${FUZZ_OUT:-$(mktemp -d)}
mkdir -p "$OUT"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
COMMON="-g -O1 -std=gnu99 -I../.. -D_GNU_SOURCE"
srcs() {
	case $1 in
	pipe) echo "fuzz_pipe.c ../../pipe.c ../../vendor/monocypher/monocypher.c" ;;
	turn) echo "fuzz_turn.c ../../turn.c ../../pipe.c ../../vendor/monocypher/monocypher.c" ;;
	rdv)  echo "fuzz_rdv.c" ;;
	esac
}
CLANG=$(command -v clang || true)
[ -n "${FUZZ_DRIVER:-}" ] && CLANG=   # force the gcc driver
if [ -n "$CLANG" ] && echo 'int LLVMFuzzerTestOneInput(const unsigned char*d,unsigned long n){return 0;}' |
	"$CLANG" -x c -fsanitize=fuzzer - -o "$OUT/probe" 2>/dev/null; then mode=libfuzzer; else mode=driver; fi
echo "== fuzzing the internet parsers ($mode)"
fail=0
for t in $TARGETS; do
	# The driver build also writes the seeds libFuzzer starts from.
	${CC:-cc} $COMMON $SAN -o "$OUT/$t-driver" $(srcs $t) || { echo "  FAIL $t: build"; fail=1; continue; }
	if [ $mode = libfuzzer ]; then
		mkdir -p "$OUT/$t-corpus"
		"$OUT/$t-driver" --seeds "$OUT/$t-corpus"
		"$CLANG" $COMMON $SAN -fsanitize=fuzzer -DFUZZ_LIBFUZZER -o "$OUT/$t-fuzz" $(srcs $t) ||
			{ echo "  FAIL $t: libFuzzer build"; fail=1; continue; }
		(cd "$OUT" && "./$t-fuzz" -max_total_time="$SECONDS_EACH" -max_len=2048 -print_final_stats=1 \
			"$t-corpus" > "$t.log" 2>&1)
		r=$?
		runs=$(sed -n 's/^stat::number_of_executed_units: *//p' "$OUT/$t.log")
		cov=$(grep -o 'cov: [0-9]*' "$OUT/$t.log" | tail -1)
		if [ $r -eq 0 ]; then echo "  ok   $t: ${runs:-?} inputs in ${SECONDS_EACH}s, $cov, no crash"
		else echo "  FAIL $t: see $OUT/$t.log"; tail -30 "$OUT/$t.log" | sed 's/^/       /'; fail=1; fi
	else
		if "$OUT/$t-driver" "$RUNS" > "$OUT/$t.log" 2>&1; then echo "  ok   $t: $(tail -1 "$OUT/$t.log")"
		else echo "  FAIL $t: see $OUT/$t.log"; tail -30 "$OUT/$t.log" | sed 's/^/       /'; fail=1; fi
	fi
done
[ $fail -eq 0 ] && [ -z "${FUZZ_OUT:-}" ] && rm -rf "$OUT"
[ $fail -eq 0 ] && echo PASS || echo FAIL
exit $fail
