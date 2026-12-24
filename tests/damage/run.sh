#!/bin/sh
# run.sh -- every byte of a small index damaged in turn (damage.c says how).
# Exit 0 = pass, 1 = fail, 77 = SKIP (nothing built to link against).
root=$(cd "$(dirname "$0")/../.." && pwd)
[ -f "$root/c/embed.o" ] || { echo "  SKIP c/ not built (run make first)"; exit 77; }
objs=$(ls "$root"/c/*.o "$root"/c/crypto/*.o | grep -v -e '/main\.o$' -e '/tests\.o$')
shm=/dev/shm; [ -w "$shm" ] || shm=${TMPDIR:-/tmp}
work=$(mktemp -d "$shm/ais_damage.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT
# shellcheck disable=SC2086
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -I"$root/c" "$root/tests/damage/damage.c" \
    $objs -o "$work/damage" -lpthread || exit 1
pids=; rc=0
for kind in 0 1 2 3; do
    "$work/damage" "$work/index$kind" $kind > "$work/out$kind" & pids="$pids $!"
done
for p in $pids; do wait "$p" || rc=1; done
cat "$work"/out?
exit $rc
