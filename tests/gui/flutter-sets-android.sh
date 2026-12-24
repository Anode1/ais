#!/bin/sh
# flutter-sets-android.sh -- a tag sync and the three actions on a set, driven
# through the REAL app on a device: a CLI peer hosts "Sync one tag" and the app
# joins by its ais://tag link; then Remove tag, Synonyms, Rename tag (to a new
# name and into a tag that has items) and Delete all these items.
#
# The widget tests inject the engine's part of these actions, so the app's
# isolates (untagAsync, renameTagAsync, matchIdsAsync, delIdsAsync) run here
# and nowhere else. Every step is asserted on the app's own index: it is copied
# off the device and asked with the CLI.
#
# DESTRUCTIVE ONLY OF ITS OWN RECORDS: three tags unique to the run, eleven
# records under them, all deleted or detached by the end.
#
# Exit 0 = pass, 1 = fail, 77 = SKIP (no device, no flutter toolchain).

set -e
root=$(cd "$(dirname "$0")/../.." && pwd)
app="$root/app/flutter"
AIS="$root/c/ais"
SDK="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-$HOME/Android/Sdk}}"
ADB="$SDK/platform-tools/adb"
EMU="$SDK/emulator/emulator"
PKG=com.aisindex.ais
PORT="${AIS_ANDROID_PORT:-$(( 9200 + $$ % 400 ))}"
TA="zsa$$"; TB="zsb$$"; TC="zsc$$"; TR="zsr$$"

command -v flutter >/dev/null 2>&1 || { echo "  SKIP no flutter SDK"; exit 77; }
[ -x "$ADB" ] || { echo "  SKIP no adb (\$ANDROID_SDK_ROOT)"; exit 77; }
[ -x "$AIS" ] || { echo "  SKIP no c/ais (run make)"; exit 77; }

work=$(mktemp -d "${TMPDIR:-/tmp}/ais_sets.XXXXXX")
booted_here=""; peer_pid=""
cleanup() {
    [ -n "$peer_pid" ] && kill "$peer_pid" 2>/dev/null
    [ -n "$booted_here" ] && kill "$booted_here" 2>/dev/null
    rm -rf "$work"
    return 0
}
trap cleanup EXIT INT TERM

dev=$("$ADB" devices | awk 'NR>1 && $2=="device" {print $1; exit}')
[ -z "$dev" ] || { ANDROID_SERIAL=${ANDROID_SERIAL:-$dev}; export ANDROID_SERIAL; }
if [ -z "$dev" ]; then
    [ -n "${AIS_ANDROID_BOOT:-}" ] || { echo "  SKIP no device attached (AIS_ANDROID_BOOT=1 to boot an AVD)"; exit 77; }
    [ -x "$EMU" ] || { echo "  SKIP no emulator and no device attached"; exit 77; }
    avd=$("$EMU" -list-avds 2>/dev/null | head -1)
    [ -n "$avd" ] || { echo "  SKIP no AVD defined"; exit 77; }
    "$EMU" -avd "$avd" -no-window -no-audio -no-boot-anim -no-snapshot \
           -gpu swiftshader_indirect >"$work/emu.log" 2>&1 &
    booted_here=$!
    i=0
    while [ $i -lt 90 ]; do
        [ "$("$ADB" shell getprop sys.boot_completed 2>/dev/null | tr -d '\r')" = "1" ] && break
        i=$((i + 1)); sleep 5
    done
    [ "$("$ADB" shell getprop sys.boot_completed 2>/dev/null | tr -d '\r')" = "1" ] || {
        echo "  SKIP emulator did not finish booting"; exit 77; }
fi

# --- uiautomator helpers (Flutter text is content-desc: GUI_TESTING.md) -------
ui_dump() {
    "$ADB" shell uiautomator dump /sdcard/ais_sets.xml >/dev/null 2>&1 || return 1
    # without the marks a row of synonyms has around each name (U+2068, U+2069)
    "$ADB" shell cat /sdcard/ais_sets.xml 2>/dev/null | tr -d '\r' |
        LC_ALL=C sed "s/$(printf '\342\201')[$(printf '\250\251')]//g; s/&#829[67];//g"
}
node_bounds() {
    printf '%s' "$1" | tr '<' '\n' | grep -F "$2" |
    grep -o 'bounds="\[[0-9]*,[0-9]*\]\[[0-9]*,[0-9]*\]"' | head -1 |
    sed 's/bounds="\[//; s/\]\[/ /; s/\]"//; s/,/ /g'
}
tap_bounds() { set -- $1; "$ADB" shell input tap $(( ($1 + $3) / 2 )) $(( ($2 + $4) / 2 )) >/dev/null 2>&1; }
# tap_text NEEDLE [tries]
tap_text() {
    needle=$1; tries=${2:-6}; i=0
    while [ $i -lt "$tries" ]; do
        b=$(node_bounds "$(ui_dump)" "$needle" || true)
        if [ -n "$b" ]; then tap_bounds "$b"; return 0; fi
        i=$((i + 1)); sleep 2
    done
    return 1
}
on_screen() { ui_dump | grep -qF "$1"; }
size=$("$ADB" shell wm size | tr -d '\r' | awk '{print $3}')
sw=${size%x*}; sh=${size#*x}
# tap_row NEEDLE -- a Tags row can sit below the fold on a device with many tags
tap_row() {
    i=0
    while [ $i -lt 8 ]; do
        tap_text "$1" 2 && return 0
        "$ADB" shell input swipe $((sw / 2)) $((sh * 7 / 10)) $((sw / 2)) $((sh * 3 / 10)) 300 >/dev/null 2>&1
        i=$((i + 1)); sleep 1
    done
    return 1
}
# type_field TEXT -- into the first text field on screen, and read it back
type_field() {
    try=0
    while [ $try -lt 2 ]; do
        b=$(node_bounds "$(ui_dump)" 'class="android.widget.EditText"' || true)
        [ -n "$b" ] || return 1
        tap_bounds "$b"; sleep 2
        "$ADB" shell input text "$1" >/dev/null 2>&1; sleep 2
        ui_dump | grep -qF "text=\"$1\"" && return 0
        i=0; while [ $i -lt 30 ]; do "$ADB" shell input keyevent 67 >/dev/null 2>&1; i=$((i+1)); done
        try=$((try + 1))
    done
    return 1
}

# The app's index, copied off the device, answers through the CLI.
pull() {
    rm -rf "$work/idx"; mkdir -p "$work/idx"
    "$ADB" exec-out run-as "$PKG" tar c -C app_flutter ais 2>/dev/null | tar x -C "$work/idx"
}
under()   { "$AIS" -f "$work/idx/ais" "$1" 2>/dev/null | grep -c . || true; }
records() { "$AIS" -f "$work/idx/ais" --stats 2>/dev/null | awk '/^records:/{print $2}'; }

pass=0; fail=0
ok()  { pass=$((pass+1)); echo "  ok   $1"; }
bad() { fail=$((fail+1)); echo "  FAIL $1"
        "$ADB" exec-out screencap -p > "$work/fail-$fail.png" 2>/dev/null || true; }
is()  { [ "$1" = "$2" ] && ok "$3" || bad "$3 (got $1, want $2)"; }
die() { echo "  FAIL $1"; "$ADB" exec-out screencap -p > "$work/fail-die.png" 2>/dev/null || true
        echo "       screenshots are in $work (kept)"; trap - EXIT
        [ -n "$peer_pid" ] && kill "$peer_pid" 2>/dev/null; exit 1; }

# --- build and install ----------------------------------------------------------
abi=$("$ADB" shell getprop ro.product.cpu.abi 2>/dev/null | tr -d '\r')
case $abi in
    x86_64)      tp=android-x64 ;;
    arm64-v8a)   tp=android-arm64 ;;
    armeabi-v7a) tp=android-arm ;;
    *)           echo "  SKIP unknown device ABI '$abi'"; exit 77 ;;
esac
. "$root/tests/gui/android-apk.sh"
apk_build "$app" debug "$tp" "$work/build.log" || {
    echo "  FAIL APK build"; tail -15 "$work/build.log" | sed 's/^/       /'; exit 1; }
"$ADB" install -r -d "$app/build/app/outputs/flutter-apk/app-debug.apk" >"$work/install.log" 2>&1 || {
    echo "  FAIL could not install the APK"; tail -5 "$work/install.log" | sed 's/^/       /'; exit 1; }
"$ADB" shell am force-stop "$PKG" >/dev/null 2>&1 || true
"$ADB" shell monkey -p "$PKG" -c android.intent.category.LAUNCHER 1 >/dev/null 2>&1
sleep 12

# --- the peer: 5 under A, 1 under A and C, 3 under B, 2 under C -----------------
"$AIS" -f "$work/peer" --init >/dev/null
for i in 1 2 3 4 5; do "$AIS" -f "$work/peer" -v "SETS-$$-a$i" "$TA" >/dev/null; done
"$AIS" -f "$work/peer" -v "SETS-$$-ac" "$TA" "$TC" >/dev/null
for i in 1 2 3; do "$AIS" -f "$work/peer" -v "SETS-$$-b$i" "$TB" >/dev/null; done
for i in 1 2; do "$AIS" -f "$work/peer" -v "SETS-$$-c$i" "$TC" >/dev/null; done

# tag_sync TAG -- the peer hosts one round for TAG, the app joins by the link
tag_sync() {
    "$AIS" -f "$work/peer" --sync --serve "$PORT" --just "$1" >"$work/peer.log" 2>&1 &
    peer_pid=$!
    sleep 3
    tok=$(grep -o 'token [0-9a-f]*' "$work/peer.log" | awk '{print $2}')
    [ -n "$tok" ] || die "the CLI peer never printed a token"
    "$ADB" shell am start -a android.intent.action.VIEW \
           -d "ais://tag?host=10.0.2.2%3A$PORT\&token=$tok\&tag=$1" >/dev/null 2>&1
    sleep 5
    on_screen 'content-desc="Sync one tag?"' || die "the ais://tag link did not open the question"
    tap_text "content-desc=\"Sync $1\"" || die "no 'Sync $1' button"
    sleep 9
    wait "$peer_pid" 2>/dev/null || true
    peer_pid=""
}

base=$(pull; records)

# --- SYNC ONE TAG ---------------------------------------------------------------
tag_sync "$TA"
pull
is "$(under "$TA")" 6 "tag sync: the 6 items under the tag arrived"
is "$(under "$TC")" 0 "tag sync: only the chosen tag came with them"
tag_sync "$TB"
tag_sync "$TC"
pull
is "$(under "$TB")" 3 "tag sync: a second tag, 3 items"
is "$(under "$TC")" 3 "tag sync: an item already here gained the third tag"
is "$(records)" $((base + 11)) "tag sync: 11 items in all, the shared one once"

# --- REMOVE TAG -----------------------------------------------------------------
tap_text 'content-desc="Tags&#10;' || die "no Tags tab"
sleep 3
tap_row "content-desc=\"Actions for $TB\"" || die "no row menu for $TB"
sleep 2
tap_text 'content-desc="Remove tag"' || die "no 'Remove tag' in the row menu"
sleep 1
on_screen "content-desc=\"$TB&#10;" && bad "remove tag: the row stayed" \
                                    || ok "remove tag: the row left at once"
tap_text 'content-desc="UNDO"' 3 || die "no UNDO after Remove tag"
sleep 7
pull
is "$(under "$TB")" 3 "remove tag: UNDO kept the tag on its 3 items"
tap_row "content-desc=\"Actions for $TB\"" || die "no row for $TB after UNDO"
sleep 2
tap_text 'content-desc="Remove tag"' || die "no 'Remove tag' the second time"
sleep 8                                   # past the 5 s Undo window
pull
is "$(under "$TB")" 0 "remove tag: the tag is off its items"
is "$(records)" $((base + 11)) "remove tag: and the items are all kept"

# --- SYNONYMS -------------------------------------------------------------------
# A has 6 items and C 3, one of them the same. The CLI's recall reads synonyms too.
tap_row "content-desc=\"Actions for $TA\"" || die "no row menu for $TA"
sleep 2
tap_text 'content-desc="Synonyms"' || die "no 'Synonyms' in the row menu"
sleep 3
on_screen "content-desc=\"Synonyms of $TA\"" || die "no Synonyms dialog"
type_field "$TC" || die "could not type the synonym"
on_screen "$TC has 3 items." && ok "synonyms: the dialog says the other tag has 3 items" \
                             || bad "synonyms: no word that $TC has 3 items"
tap_text 'content-desc="Add"' || die "no Add button"
sleep 2
on_screen "Remove $TC" && ok "synonyms: the dialog lists it" || bad "synonyms: $TC is not listed"
tap_text 'content-desc="Close"' || die "no Close button"
sleep 2
on_screen "content-desc=\"$TA  = $TC&#10;6" && ok "synonyms: the row names it and keeps its own count" \
                                            || bad "synonyms: the row of $TA does not say = $TC"
pull
is "$(under "$TA")" 8 "synonyms: one tag finds the 8 items of both"
tap_text "content-desc=\"$TA  = $TC&#10;6" || die "no row to tap"
sleep 4
on_screen 'content-desc="8 results"' && ok "synonyms: a tap on the row finds them in the app" \
                                     || bad "synonyms: the app does not find 8"
on_screen "Also the items tagged $TC." && ok "synonyms: and says whose they are" \
                                       || bad "synonyms: no line above the results"
tap_text 'content-desc="Tags&#10;' || die "no Tags tab after the search"
sleep 3
tap_row "content-desc=\"Actions for $TA\"" || die "no row menu for $TA with a synonym"
sleep 2
tap_text 'content-desc="Synonyms"' || die "no 'Synonyms' the second time"
sleep 3
tap_text "Remove $TC" || die "no cross for $TC"
sleep 2
tap_text 'content-desc="Close"' || die "no Close button the second time"
pull
is "$(under "$TA")" 6 "synonyms: taken out, each tag finds its own again"

# --- RENAME TAG -----------------------------------------------------------------
tap_row "content-desc=\"Actions for $TA\"" || die "no row menu for $TA"
sleep 2
tap_text 'content-desc="Rename tag"' || die "no 'Rename tag' in the row menu"
sleep 3
on_screen "content-desc=\"Rename $TA\"" || die "no Rename dialog"
type_field "$TR" || die "could not type the new name"
tap_text 'content-desc="Rename"' || die "no Rename button"
sleep 8                                   # the isolate renames after 5 s
pull
is "$(under "$TA")" 0 "rename: nothing is left under the old name"
is "$(under "$TR")" 6 "rename: the 6 items are under the new one"

# Into a tag that has items, and leaving the app inside the Undo window: the
# rename is done in place, and the item under both tags is counted once.
tap_row "content-desc=\"Actions for $TC\"" || die "no row menu for $TC"
sleep 2
tap_text 'content-desc="Rename tag"' || die "no 'Rename tag' for $TC"
sleep 3
type_field "$TR" || die "could not type the existing name"
on_screen "already has 6 items" && ok "rename: the dialog says the other tag has 6 items" \
                                || bad "rename: no word that $TR already has items"
tap_text 'content-desc="Rename"' || die "no Rename button for the merge"
sleep 1
"$ADB" shell input keyevent KEYCODE_HOME >/dev/null 2>&1
sleep 5
pull
is "$(under "$TC")" 0 "rename into a tag: leaving the app settled it"
is "$(under "$TR")" 8 "rename into a tag: 8 items, the shared one once"
"$ADB" shell monkey -p "$PKG" -c android.intent.category.LAUNCHER 1 >/dev/null 2>&1
sleep 6

# --- DELETE ALL THESE ITEMS -----------------------------------------------------
tap_text 'content-desc="Search&#10;' || die "no Search tab"
sleep 2
type_field "$TR" || die "could not type the search"
"$ADB" shell input keyevent 66 >/dev/null 2>&1
sleep 4
# each row's tag line, read for the whole page in one engine pass (keysOfMany)
on_screen "content-desc=\"SETS-$$-a1&#10;$TR\"" && ok "search: a row shows its tag" \
                                              || bad "search: the row SETS-$$-a1 does not show the tag $TR"
on_screen "content-desc=\"SETS-$$-c1&#10;$TR\"" && ok "search: a renamed-in row shows the tag it joined" \
                                              || bad "search: the row SETS-$$-c1 does not show the tag $TR"
open_delete() {
    tap_text 'content-desc="8 results"' || die "no '8 results' count to tap"
    sleep 2
    tap_text 'content-desc="Delete all these items"' || die "no 'Delete all these items'"
    sleep 3
    on_screen 'content-desc="Delete 8 items?"' || die "the question does not say 8 items"
}
open_delete
tap_text 'content-desc="Cancel"' || die "no Cancel"
sleep 2
open_delete
tap_text 'content-desc="Delete 8 items"' || die "no 'Delete 8 items' button"
sleep 2
on_screen 'content-desc="Deleted 8 items"' && ok "delete all: the toast says 8 items" \
                                           || bad "delete all: no 'Deleted 8 items'"
pull
is "$(under "$TR")" 8 "delete all: nothing reaches the index inside the Undo window"
tap_text 'content-desc="UNDO"' 3 || die "no UNDO after Delete all"
sleep 10
pull
is "$(under "$TR")" 8 "delete all: Cancel and UNDO deleted nothing"
open_delete
tap_text 'content-desc="Delete 8 items"' || die "no 'Delete 8 items' the second time"
sleep 11                                  # past the 8 s Undo window
pull
is "$(under "$TR")" 0 "delete all: the 8 items are gone"
is "$(records)" $((base + 3)) "delete all: and no other item with them"

"$ADB" shell am force-stop "$PKG" >/dev/null 2>&1 || true
"$ADB" shell monkey -p "$PKG" -c android.intent.category.LAUNCHER 1 >/dev/null 2>&1
sleep 10
pull
is "$(under "$TR")" 0 "delete all: still gone after a restart"

# Leave the device as found: the 3 items that lost their tag are this run's.
"$AIS" -f "$work/idx/ais" --stats >/dev/null 2>&1 || bad "the app's index does not open with the CLI"

if [ "$fail" -eq 0 ]; then
    echo "  ok   tag sync, Remove tag, Synonyms, Rename tag, Delete all on Android ($pass checks on the index)"
    exit 0
fi
echo "       screenshots of the failure(s) are in $work (kept)"
trap - EXIT
exit 1
