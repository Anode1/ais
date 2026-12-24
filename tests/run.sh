#!/bin/sh
# run.sh -- the whole ais test suite (what `make ut` runs), in two groups:
#
#   CORE  the must-pass gate: engine tests (codeut), the FFI stack budget, the
#         banned names, CLI black-box (cliut), loopback and mesh sync, upgrade,
#         encrypt and the due hint over a pty, and the engine, CLI and web API
#         again in a 32-bit container.
#   GUI   the front-ends over the one engine. A layer whose toolchain is absent
#         (no curl/Chrome, no MinGW, no Flutter SDK) reports SKIP, not FAIL.
#
# A green CORE with a red or skipped GUI is fine to commit. Exit is non-zero iff
# a non-skipped layer FAILS.
#
# Usage:  make ut        (or  sh tests/run.sh)
#         AIS_UT_ANDROID32=1 make ut     also the app on 32-bit ARM, whatever changed

root=$(cd "$(dirname "$0")/.." && pwd)
AIS="$root/c/ais"
fail_core=0; fail_gui=0; skips=0

bar() { echo "============================================================"; }
sub() { echo "------------------------------------------------------------"; }

layer() {  # layer FAILVAR LABEL CMD...
    var=$1; label=$2; shift 2
    out=$("$@" 2>&1); rc=$?
    case $rc in
        0)  v=PASS ;;
        77) v=SKIP; skips=$((skips + 1)) ;;
        *)  v=FAIL; eval "$var=1" ;;
    esac
    printf '  %-26s %s\n' "$label" "$v"
    [ $rc -eq 0 ] || [ $rc -eq 77 ] || echo "$out" | sed 's/^/      | /'
}

bar; echo "ais test suite"; bar
make -C "$root/c" >/dev/null 2>&1 || { echo "build FAILED -- aborting"; exit 1; }

echo "CORE  (engine, cli, ffi, sync, upgrade, pty, 32-bit -- the must-pass gate; keep green)"
sub
layer fail_core "engine (codeut)"       make -C "$root/c" ut
layer fail_core "ffi stack budget"     sh "$root/tests/stack/run.sh"
layer fail_core "damaged files"        sh "$root/tests/damage/run.sh"
layer fail_core "banned names (grep)"  sh "$root/tests/ffi-abi.sh"
layer fail_core "cli (cliut)"           sh "$root/tests/cli.sh" "$AIS"
layer fail_core "two-way sync (loopback)" sh "$root/tests/sync.sh" "$AIS"
layer fail_core "tag sync (loopback)"   sh "$root/tests/tagsync.sh" "$AIS"
layer fail_core "mesh sync (four devices)" sh "$root/tests/mesh.sh" "$AIS"
layer fail_core "upgrade from a release" sh "$root/tests/upgrade.sh" "$AIS"
layer fail_core "encrypt over a pty"    sh "$root/tests/pty/encrypt.sh" "$AIS"
layer fail_core "due hint over a pty"   sh "$root/tests/pty/due.sh" "$AIS"
layer fail_core "engine on a 32-bit ABI" sh "$root/tests/abi32/run.sh"

echo "GUI  (one engine, many front-ends; absent toolchain = SKIP)"
AIS_APK_RUN="ut$$"; export AIS_APK_RUN      # the Android layers share one APK build
sub
layer fail_gui  "web api (uiut)"        sh "$root/tests/gui/serve.sh" "$AIS"
layer fail_gui  "web render (uiut)"     sh "$root/tests/gui/ui.sh" "$AIS"
layer fail_gui  "web interact (uiut)"   sh "$root/tests/gui/inter.sh" "$AIS"
layer fail_gui  "windows cross-build"   sh "$root/tests/gui/windows.sh"
layer fail_gui  "windows launcher"      sh "$root/tests/gui/windows-launcher.sh" "$root/gui/win/ais-gui.exe"
layer fail_gui  "windows installer"     sh "$root/tests/gui/windows-installer.sh" "$(ls "$root"/releases/windows/*-setup.exe 2>/dev/null | tail -1)"
layer fail_gui  "flutter app"           sh "$root/tests/gui/flutter.sh"
layer fail_gui  "flutter sync ui"       sh "$root/tests/gui/flutter-sync.sh"
layer fail_gui  "flutter add/edit/delete" sh "$root/tests/gui/flutter-crud-android.sh"
layer fail_gui  "flutter sets (android)"  sh "$root/tests/gui/flutter-sets-android.sh"
# Two more Gradle builds and a pass under ARM translation: run when asked
# (AIS_UT_ANDROID32=1, which the release gate sets) or when the FFI seam differs
# from the last tag. tests/ffi-abi.sh guards the binding on every run.
last=$(git -C "$root" describe --tags --abbrev=0 2>/dev/null)
if [ -n "${AIS_UT_ANDROID32:-}" ] || [ -z "$last" ] ||
   ! git -C "$root" diff --quiet "$last" -- app/flutter/lib/ais_ffi.dart c/embed.h c/embed.c; then
    layer fail_gui  "flutter on 32-bit ARM"  sh "$root/tests/gui/flutter-crud-android32.sh"
else
    printf '  %-26s %s\n' "flutter on 32-bit ARM" "SKIP (FFI seam unchanged since $last; AIS_UT_ANDROID32=1 runs it)"
    skips=$((skips + 1))
fi
layer fail_gui  "flutter sync (android)" sh "$root/tests/gui/flutter-sync-android.sh"
layer fail_gui  "flutter host (android)"  sh "$root/tests/gui/flutter-host-android.sh"

bar
cs=$([ $fail_core -eq 0 ] && echo PASS || echo FAIL)
gs=$([ $fail_gui  -eq 0 ] && echo PASS || echo FAIL)
printf 'CORE: %s    GUI: %s    (skipped: %d)\n' "$cs" "$gs" "$skips"
bar
[ $fail_core -eq 0 ] && [ $fail_gui -eq 0 ]
