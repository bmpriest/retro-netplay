#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT HUP INT TERM
${CC:-cc} -Wall -Wextra -std=gnu99 -I app testing/test-whats-new.c app/onboarding.c -o "$out/whats-new"
"$out/whats-new" launcher/common/pak_onboarding.json
