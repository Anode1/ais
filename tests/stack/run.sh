#!/bin/sh
# run.sh -- assert the engine still fits the FFI seam's stack budget.
#
# WHY THIS EXISTS. The Flutter app calls the engine from a Dart isolate thread,
# not from main(), and that thread's stack is a fraction of a process's default.
# c/ais.c names 512 KB for it. A change once doubled ais_put_at's frame and took
# the primary save path past that figure; every test in the suite stayed green,
# because none of them measured stack. On a phone that is not a test failure, it
# is the app dying when the user saves a note.
#
# ais.c's own comment is the budget, so keep the two in step if it ever moves.
#
# Exit 0 = pass, 1 = fail, 77 = SKIP (nothing built to link against).

set -e
root=$(cd "$(dirname "$0")/../.." && pwd)
here="$root/tests/stack"

BUDGET_KB=512          # what the FFI seam gives us (c/ais.c)
#
# A limit PER PATH, just above what each needs today, not one loose number near
# the budget: a single 448 KB bar let a deliberate 128 KB regression on the save
# path pass, because that path only needs ~256 KB and had the whole budget to
# grow into before anything complained. The point is to catch the growth on the
# way, while there is still room to land -- so each of these should sit roughly
# 64 KB above its measured floor. If one trips, either the path grew a buffer or
# it genuinely needs more; raise the number DELIBERATELY, never reflexively, and
# never past BUDGET_KB.

[ -f "$root/c/embed.o" ] || { echo "  SKIP c/ not built (run make first)"; exit 77; }

objs=$(ls "$root"/c/*.o 2>/dev/null | grep -v '/main\.o$' | grep -v '/tests\.o$' | tr '\n' ' ')
cobjs=$(ls "$root"/c/crypto/*.o 2>/dev/null | tr '\n' ' ')
[ -n "$objs" ] || { echo "  SKIP no engine objects"; exit 77; }

work=$(mktemp -d "${TMPDIR:-/tmp}/ais_stack.XXXXXX")
bin="$work/ffi_stack"
cleanup() { rm -rf "$work"; }
trap cleanup EXIT

if ! cc -std=c99 -O2 -I"$root/c" "$here/ffi_stack.c" $objs $cobjs -o "$bin" -lpthread 2>"$work/cc.log"; then
    echo "  SKIP cannot link the harness (no pthread?)"
    sed 's/^/       /' "$work/cc.log" | head -5
    exit 77
fi

# A seeded index, and a shared folder holding a peer bundle to import.
src="$work/src"; folder="$work/folder"
mkdir -p "$folder"
"$root/c/ais" -f "$src" --init >/dev/null
i=1
while [ $i -le 40 ]; do
    "$root/c/ais" -f "$src" -v "http://x/$i" alpha beta >/dev/null
    i=$((i + 1))
done
"$root/c/ais" -f "$src" -v "http://x/1" gamma >/dev/null      # a post-creation attach (T|)
"$root/c/ais" -f "$src" --del 5 -y >/dev/null                 # and a delete (D|)
"$root/c/ais" -f "$src" --sync-folder "$folder" >/dev/null

# A 50-row Pocket-shaped CSV for the links import.
links="$work/pocket.csv"
printf 'title,url,time_added,tags,status\n' > "$links"
i=1
while [ $i -le 50 ]; do
    printf 'Page %d,https://x.example/%d,1690000000,alpha|beta,unread\n' $i $i >> "$links"
    i=$((i + 1))
done

rc=0
check() {                       # check <mode> <label> <limit-KB>
    mode=$1; label=$2; limit=$3; idx="$work/idx.$mode"
    rm -rf "$idx"
    if [ "$mode" = resurrect ]; then
        "$root/c/ais" -f "$idx" --init >/dev/null
        "$root/c/ais" -f "$idx" -v "http://x/stacktest" alpha >/dev/null
        "$root/c/ais" -f "$idx" --del 1 -y >/dev/null
        m=store
    elif [ "$mode" = due ]; then
        "$root/c/ais" -f "$idx" --init >/dev/null
        "$root/c/ais" -f "$idx" -v "flush the tank" tank due:2020 >/dev/null
        m=due
    elif [ "$mode" = recent ]; then
        "$root/c/ais" -f "$idx" --init >/dev/null
        "$root/c/ais" -f "$idx" -v "one" alpha apple >/dev/null
        "$root/c/ais" -f "$idx" -v "two" alpha >/dev/null
        "$root/c/ais" -f "$idx" -v "three" alpha >/dev/null
        "$root/c/ais" -f "$idx" --del 2 -y >/dev/null       # a tomb, so the id set is read
        "$root/c/ais" -f "$idx" --update 1 -- -apple >/dev/null   # a detach, so ktomb is
        "$root/c/ais" -f "$idx" --add 1 -v "one more" >/dev/null
        rm -f "$idx/multi" "$idx/off"                       # so the store answers for that line
        m=recent
    elif [ "$mode" = tags ] || [ "$mode" = keysmany ]; then
        "$root/c/ais" -f "$idx" --init >/dev/null
        "$root/c/ais" -f "$idx" -v "one" alpha apple >/dev/null
        "$root/c/ais" -f "$idx" -v "two" alpha >/dev/null
        "$root/c/ais" -f "$idx" --del 2 -y >/dev/null       # a tomb, so the id set is read
        m=$mode
    elif [ "$mode" = untag ] || [ "$mode" = rename ] || [ "$mode" = synonym ]; then
        "$root/c/ais" -f "$idx" --init >/dev/null
        "$root/c/ais" -f "$idx" -v "one" alpha apple >/dev/null
        "$root/c/ais" -f "$idx" -v "two" alpha >/dev/null
        m=$mode
    else
        "$root/c/ais" -f "$idx" --init >/dev/null
        m=$mode
    fi
    arg=$folder
    case $mode in
        links)     arg=$links ;;
        linkshtml) arg="$root/tests/fixtures/bookmarks.html"; m=links ;;
    esac
    if "$bin" "$limit" "$idx" "$arg" "$m" >/dev/null 2>&1; then
        echo "  ok   $label fits ${limit}KB (budget ${BUDGET_KB}KB)"
    else
        echo "  FAIL $label needs more than ${limit}KB of stack"
        echo "       The FFI seam gives ~${BUDGET_KB}KB (see c/ais.c). Look for a new"
        echo "       AIS_LINE_MAX buffer on this path; one key is AIS_KEY_MAX."
        rc=1
    fi
}

# Measured floors today: 224 / 288 / 352 / 340 / 340 / 160 / 144 KB, 224 for Remove tag and Rename tag, 160 for the tags of a search page and for synonyms, 288 for a Recent page, and 320 for the tag sync below (a CSV and an HTML
# alike, since each parser's frame is gone before the store pass runs). Each
# limit is one 64 KB step above its floor, exactly one AIS_LINE_MAX buffer of
# room, so re-adding a line-sized buffer to any of these paths trips it, which
# is the regression that went unnoticed and the whole reason this exists.
check store     "save a record"            272   # the primary command  (floor 224)
check resurrect "re-save a deleted record" 336   # the longer save branch (floor 288)
check folder    "import a shared folder"   400   # the app's auto-sync   (floor 352)
check links     "import a links CSV"       404   # the app's Import bookmarks (floor 340)
check linkshtml "import a bookmarks HTML"  404   # the same path, the HTML parser (floor 340)
check due       "the due rows (Recent on open)" 224   # readdir + ais_get + a seek per row (floor 160)
check recent    "a Recent page, in a project too" 336   # the store pass, started over once, the rows (floor 288)
check tags      "tag completions (a keystroke)" 208   # shard readdir + tomb set + top-N (floor 144)
check keysmany  "the tags of a search page" 224   # the tag list, then ais_get per tag (floor 160)
check untag     "remove a tag"             272   # one ais_update per record (floor 224)
check rename    "rename a tag"             272   # the same sweep (floor 224)
check synonym   "synonyms, and a search over them" 224   # the pairs, then a stream per tag of the group (floor 160)
check relock    "edit a locked note"       240   # decrypt, seal, set_value (floor 192)

# Sync one tag, joining. It needs a live host, so it is set up here and not in
# check(): a CLI host on the seeded index (40 records under alpha), and a joiner
# index that takes these branches of ais_merge_put_key: a value it already has
# under the tag, one it has under another tag, one it deleted (the host's copy
# is older, so it stays deleted), and the rest new.
tagsync() {                     # tagsync <limit-KB> ; 0 = fits
    limit=$1; idx="$work/idx.tagsync"; port=$((18900 + $$ % 500))
    rm -rf "$idx"
    "$root/c/ais" -f "$idx" --init >/dev/null
    "$root/c/ais" -f "$idx" -v "http://x/2" alpha >/dev/null
    "$root/c/ais" -f "$idx" -v "http://x/3" elsewhere >/dev/null
    "$root/c/ais" -f "$idx" -v "http://x/4" alpha >/dev/null
    "$root/c/ais" -f "$idx" --del 3 -y >/dev/null
    "$root/c/ais" -f "$idx" -v "mine only" alpha >/dev/null
    : > "$work/host.log"
    "$root/c/ais" -f "$src" --sync --serve "$port" --just alpha >"$work/host.log" 2>&1 &
    hpid=$!
    tok=; i=0
    while [ $i -lt 40 ] && [ -z "$tok" ]; do
        tok=$(grep -oE 'token [0-9a-f]{32}' "$work/host.log" 2>/dev/null | awk '{print $2}')
        [ -n "$tok" ] || sleep 0.25
        i=$((i + 1))
    done
    r=1
    [ -n "$tok" ] && "$bin" "$limit" "$idx" "http://127.0.0.1:$port $tok" tagsync >/dev/null 2>&1 && r=0
    kill "$hpid" 2>/dev/null; wait "$hpid" 2>/dev/null
    return $r
}
if [ -n "${AIS_STACK_PROBE:-}" ]; then      # print the floor, for setting the limit below
    for kb in 128 160 192 224 256 288 320 352 384 416; do
        if tagsync $kb; then echo "  tagsync floor: ${kb}KB"; break; fi
    done
fi
if tagsync 384; then                        # (floor 320)
    echo "  ok   sync one tag (joining) fits 384KB (budget ${BUDGET_KB}KB)"
else
    echo "  FAIL sync one tag (joining) needs more than 384KB of stack"
    echo "       or its host did not start: $(cat "$work/host.log" 2>/dev/null | head -2)"
    rc=1
fi

exit $rc
