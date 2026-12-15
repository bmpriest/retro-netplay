#!/bin/sh
# Only Netplay's own AP is stopped by Netplay-Beta: testing/test-hotspot-owner.c,
# run for NextUI and for spruce (which Onion and muOS share).
set -eu
cd "$(dirname "$0")/.."
if [ "${1:-}" != --inside ]; then
	# Never run the body outside: it makes Netplay kill daemons by name.
	unshare -Urnpfm --mount-proc true 2>/dev/null || {
		echo "hotspot owner: skipped (needs unprivileged namespaces)"
		exit 0
	}
	exec unshare -Urnpfm --mount-proc sh "testing/test-hotspot-owner.sh" --inside
fi
mount -t tmpfs tmpfs /tmp
out=/tmp/owner
mkdir -p "$out/daemons" "$out/bin" "$out/state"
cat > "$out/daemon.c" <<'C'
#include <unistd.h>
int main(void) { for (;;) pause(); }
C
${CC:-cc} "$out/daemon.c" -o "$out/daemons/hostapd"
cp "$out/daemons/hostapd" "$out/daemons/udhcpd"
cp "$out/daemons/hostapd" "$out/daemons/wpa_supplicant"
for tool in ip iw wpa_cli hostapd udhcpd; do
	printf '#!/bin/sh\necho "%s $*" >> "%s/calls"\n' "$tool" "$out" > "$out/bin/$tool"
	chmod +x "$out/bin/$tool"
done
# An iw that lists nothing would leave NS_hotspotStart without an interface.
printf '#!/bin/sh\necho "iw $*" >> "%s/calls"\n[ "$*" = dev ] && printf "Interface devbridge-ap\\n\\ttype AP\\n"\nexit 0\n' "$out" > "$out/bin/iw"
rc=0
for build in nextui spruce; do
	define=
	[ "$build" = nextui ] || define=-DNETPLAY_SPRUCE
	# shellcheck disable=SC2086
	${CC:-cc} -std=gnu99 $define -ffunction-sections -fdata-sections -I app -I shim \
	 testing/test-hotspot-owner.c app/engines.c app/linkreq.c -Wl,--gc-sections -ldl -o "$out/test-$build" 2>"$out/build" ||
		{ cat "$out/build"; exit 1; }
	echo "== $build"
	PATH="$out/bin:$PATH" "$out/test-$build" "$out" 2>"$out/log" || rc=1
done
exit $rc
