#!/bin/sh
# tagsync.sh -- `ais --sync ... --just TAG` between two CLI peers over loopback.
#
# A tag sync moves the records under one tag, both ways, and only adds. This
# pins what must NOT happen as well: no other tag and no other record crosses,
# nothing is deleted or untagged on either side, and a peer that was not told
# the same tag fails the handshake with nothing moved. That last case is run
# against the previous RELEASE too, built from its tag into a cache under
# $TMPDIR: an older ais that joins a tag host would otherwise send its whole
# index.
#
# Usage:  sh tests/tagsync.sh [path-to-ais]      (default ./c/ais)

AIS=${1:-./c/ais}
case $AIS in
    /*) ;;
    *)  AIS=$(cd "$(dirname "$AIS")" && pwd)/$(basename "$AIS") ;;
esac
ROOT=$(cd "$(dirname "$0")/.." && pwd)
pass=0
fail=0

ok() {
    if printf '%s' "$3" | grep -q -- "$2"; then
        pass=$((pass + 1)); echo "  ok   $1"
    else
        fail=$((fail + 1)); echo "  FAIL $1 -- expected '$2' in: [$3]"
    fi
}
no() {
    if printf '%s' "$3" | grep -q -- "$2"; then
        fail=$((fail + 1)); echo "  FAIL $1 -- '$2' must NOT appear in: [$3]"
    else
        pass=$((pass + 1)); echo "  ok   $1"
    fi
}
okeq() {
    if [ "$2" = "$3" ]; then pass=$((pass + 1)); echo "  ok   $1"
    else fail=$((fail + 1)); echo "  FAIL $1 -- expected '$2', got '$3'"; fi
}

W=$(mktemp -d "${TMPDIR:-/tmp}/ais_tagsync.XXXXXX") || exit 2
# The host's pid goes through a file: host() runs inside $(...), a subshell, so
# a variable it set would be gone, and a host left armed after a join that was
# meant to fail would hold the port for its full 120 s.
stop_host() {
    if [ -s "$W/host.pid" ]; then
        kill "$(cat "$W/host.pid")" 2>/dev/null
        : > "$W/host.pid"
    fi
}
# The exchange is over when the host process has gone: wait for that, bounded.
host_done() {
    [ -s "$W/host.pid" ] || return 0
    i=0
    while [ $i -lt 40 ] && kill -0 "$(cat "$W/host.pid")" 2>/dev/null; do
        i=$((i + 1)); sleep 0.25
    done
    stop_host
}
cleanup() { stop_host; rm -rf "$W"; }
trap cleanup EXIT INT TERM

PORT=${AIS_TAGSYNC_PORT:-8793}

# host BIN INDEX [--just TAG] -- start a host in the background, echo its token
host() {
    hbin=$1; hidx=$2; shift 2
    : > "$W/host.log"
    "$hbin" -f "$hidx" --sync --serve "$PORT" "$@" >"$W/host.log" 2>&1 &
    host_pid=$!
    echo "$host_pid" > "$W/host.pid"
    i=0
    while [ $i -lt 40 ]; do
        tok=$(grep -oE 'token [0-9a-f]{32}' "$W/host.log" 2>/dev/null | awk '{print $2}')
        [ -n "$tok" ] && { printf '%s' "$tok"; return 0; }
        kill -0 "$host_pid" 2>/dev/null || return 1
        i=$((i + 1)); sleep 0.25
    done
    return 1
}

echo "tag sync (two CLI peers over loopback)"

mkdir -p "$W/a" "$W/b"
"$AIS" -f "$W/a" -v 'milk' shop home          >/dev/null 2>&1
"$AIS" -f "$W/a" -v 'http://a-link' shop      >/dev/null 2>&1
"$AIS" -f "$W/a" -v 'a diary line' diary      >/dev/null 2>&1
"$AIS" -f "$W/a" -v 'a removed one' shop      >/dev/null 2>&1
"$AIS" -f "$W/b" -v 'bread' shop mine         >/dev/null 2>&1
"$AIS" -f "$W/b" -v 'milk' kitchen            >/dev/null 2>&1
"$AIS" -f "$W/b" -v 'b bank line' bank        >/dev/null 2>&1
"$AIS" -f "$W/b" -v 'a removed one' keepme shop >/dev/null 2>&1
# a delete and a removed tag on A: neither may reach B
rid=$("$AIS" -f "$W/a" shop 2>/dev/null | grep 'a removed one' | cut -d'|' -f1)
"$AIS" -f "$W/a" --del "$rid" -y >/dev/null 2>&1 || "$AIS" -f "$W/a" --del "$rid" >/dev/null 2>&1

TOK=$(host "$AIS" "$W/a" --just shop) || {
    echo "  SKIP could not bind port $PORT (set AIS_TAGSYNC_PORT to a free one)"
    exit 77
}
ok "host: the printed command names the tag" "\-\-just shop" "$(cat "$W/host.log")"

# A whole-index joiner against a tag host: refused, nothing moved.
plain=$("$AIS" -f "$W/b" --sync "http://127.0.0.1:$PORT" --token "$TOK" 2>&1); prc=$?
okeq "mismatch: a whole-index join against a tag host fails" "1" "$prc"
okeq "mismatch: and B received nothing" "" "$("$AIS" -f "$W/b" --find a-link 2>/dev/null)"
# A joiner naming another tag: the same.
other=$("$AIS" -f "$W/b" --sync "http://127.0.0.1:$PORT" --token "$TOK" --just diary 2>&1); orc=$?
okeq "mismatch: a join naming another tag fails" "1" "$orc"
okeq "mismatch: the diary stayed on A" "" "$("$AIS" -f "$W/b" diary 2>/dev/null)"

# The same host, the right tag: converges. The joiner spells it "Shop", which
# is the same tag, and that spelling is the one its new records are filed under.
out=$("$AIS" -f "$W/b" --sync "http://127.0.0.1:$PORT" --token "$TOK" --just Shop 2>&1)
ok "join: says what goes before it connects" "Tag Shop: 2 items here go to the other device" "$out"
ok "join: reports what moved" "2 sent, 1 arrived, 1 already here gained the tag" "$out"
ok "join: says nothing was deleted" "Nothing was deleted" "$out"
host_done
ok "host: says what goes before anyone joins" "Tag shop: 2 items here go to the other device" "$(cat "$W/host.log")"
ok "host: reports what moved" "2 sent, 1 arrived" "$(cat "$W/host.log")"

da=$("$AIS" -f "$W/a" --dump 2>/dev/null); db=$("$AIS" -f "$W/b" --dump 2>/dev/null)
ok "B got A's link under the tag alone"      "^Shop -v http://a-link$"  "$db"
ok "A got B's record under the tag alone"    "^shop -v bread$"          "$da"
ok "B's milk gained the tag and kept its own" "kitchen Shop -v milk"    "$db"
no "A's other tag did not cross"             "home"                     "$db"
no "B's other tag did not cross"             "mine"                     "$da"
no "A's diary did not cross"                 "diary"                    "$db"
no "B's bank line did not cross"             "bank"                     "$da"
# B holds the value A deleted, under the tag, so B SENDS it: A's delete is
# newer than B's copy and must hold, and B must keep its own.
ok "A's delete did not reach B"              "keepme shop -v a removed one" "$db"
no "the record A deleted did not come back to A" "a removed one"        "$da"

# A second round adds nothing.
before=$(printf '%s\n' "$db" | grep -c .)
TOK2=$(host "$AIS" "$W/a" --just shop)
if [ -n "$TOK2" ]; then
    out2=$("$AIS" -f "$W/b" --sync "http://127.0.0.1:$PORT" --token "$TOK2" --just shop 2>&1)
    host_done
    ok   "idempotent: the second round reports nothing new" "0 arrived, 0 already here" "$out2"
    okeq "idempotent: and B holds the same lines" "$before" "$("$AIS" -f "$W/b" --dump 2>/dev/null | grep -c .)"
else
    fail=$((fail+1)); echo "  FAIL idempotent: the second host did not start: $(cat "$W/host.log")"
fi

# A tag joiner against a whole-index host: refused, nothing moved.
TOK3=$(host "$AIS" "$W/a")
if [ -n "$TOK3" ]; then
    "$AIS" -f "$W/b" --sync "http://127.0.0.1:$PORT" --token "$TOK3" --just shop >/dev/null 2>&1; trc=$?
    okeq "mismatch: a tag join against a whole-index host fails" "1" "$trc"
    okeq "mismatch: A's diary still did not cross" "" "$("$AIS" -f "$W/b" diary 2>/dev/null)"
    okeq "mismatch: B's bank line still did not cross" "" "$("$AIS" -f "$W/a" bank 2>/dev/null)"
    stop_host
else
    fail=$((fail+1)); echo "  FAIL mismatch: the whole-index host did not start: $(cat "$W/host.log")"
fi

# The printed join command survives a paste whatever the tag holds.
mkdir -p "$W/q"; "$AIS" -f "$W/q" -v 'quoted' "it's&b" >/dev/null 2>&1
TOKQ=$(host "$AIS" "$W/q" --just "it's&b")
if [ -z "$TOKQ" ]; then
    fail=$((fail+1)); echo "  FAIL quoting: the host did not start: $(cat "$W/host.log")"
else
    cmd=$(grep -- '--just' "$W/host.log" | head -1 | sed 's/^ *ais //')
    mkdir -p "$W/r"
    oq=$(eval "\"\$AIS\" -f \"\$W/r\" $cmd" 2>&1)
    ok "quoting: the pasted command joins a tag holding ' and &" "1 arrived" "$oq"
    host_done
fi

# Sixteen wrong answers end a tag host: enough to stop a guesser at the tag,
# and more than stray connections on the network would add up to.
TOKG=$(host "$AIS" "$W/a" --just shop)
if [ -z "$TOKG" ]; then
    fail=$((fail+1)); echo "  FAIL guessing: the host did not start: $(cat "$W/host.log")"
else
    g=1
    while [ $g -le 15 ]; do
        "$AIS" -f "$W/b" --sync "http://127.0.0.1:$PORT" --token "$TOKG" --just "guess$g" >/dev/null 2>&1
        g=$((g + 1))
    done
    no "guessing: fifteen wrong answers do not end the host" "this code is spent" "$(cat "$W/host.log")"
    "$AIS" -f "$W/b" --sync "http://127.0.0.1:$PORT" --token "$TOKG" --just guess16 >/dev/null 2>&1
    host_done
    ok "guessing: the sixteenth does" "16 wrong answers; this code is spent" "$(cat "$W/host.log")"
    "$AIS" -f "$W/b" --sync "http://127.0.0.1:$PORT" --token "$TOKG" --just shop >/dev/null 2>&1; grc=$?
    okeq "guessing: and the right tag no longer connects" "1" "$grc"
fi

# Scopes the CLI refuses, before any socket is opened.
for bad in 'two words' 'a,b' 'a|b' '-x' 'due:2028-11'; do
    "$AIS" -f "$W/a" --sync --serve "$PORT" --just "$bad" >/dev/null 2>&1; brc=$?
    okeq "refused scope: '$bad' exits 2" "2" "$brc"
done
"$AIS" -f "$W/a" --dump --just shop >/dev/null 2>&1; jrc=$?
okeq "--just without --sync exits 2" "2" "$jrc"

# The previous release as the other peer: it knows no tag, so it must fail the
# handshake in both roles and move nothing.
OLD=
tag=$(git -C "$ROOT" describe --tags --abbrev=0 2>/dev/null)
if [ -n "$tag" ] && command -v make >/dev/null 2>&1; then
    cache="${TMPDIR:-/tmp}/ais-release-$tag"
    if [ ! -x "$cache/c/ais" ]; then
        rm -rf "$cache"; mkdir -p "$cache"
        git -C "$ROOT" archive "$tag" 2>/dev/null | tar -x -C "$cache" 2>/dev/null \
            && make -C "$cache" >/dev/null 2>&1
    fi
    [ -x "$cache/c/ais" ] && OLD="$cache/c/ais"
fi
if [ -z "$OLD" ]; then
    echo "  skip the previous release is not buildable here (no git tag or no make)"
else
    mkdir -p "$W/o"
    "$OLD" -f "$W/o" -v 'old private' secret >/dev/null 2>&1
    "$OLD" -f "$W/o" -v 'old shop item' shop >/dev/null 2>&1
    TOK4=$(host "$AIS" "$W/a" --just shop)
    if [ -z "$TOK4" ]; then
        fail=$((fail+1)); echo "  FAIL the tag host did not start: $(cat "$W/host.log")"
    else
        "$OLD" -f "$W/o" --sync "http://127.0.0.1:$PORT" --token "$TOK4" >/dev/null 2>&1; r4=$?
        okeq "release $tag joining a tag host fails"            "1" "$r4"
        okeq "release $tag: its private record did not reach A" "" "$("$AIS" -f "$W/a" secret 2>/dev/null)"
        okeq "release $tag: its shop item did not reach A"      "" "$("$AIS" -f "$W/a" --find 'old shop' 2>/dev/null)"
        okeq "release $tag: it received nothing"                "" "$("$OLD" -f "$W/o" --find a-link 2>/dev/null)"
        stop_host
    fi
    # The release hosts on ports of its own, different at each run: its port
    # probe refuses one that still has a closed connection lingering, which
    # this script, or its previous run a moment ago, left.
    PORT=$((20000 + ($$ % 20000)))
    TOK5=$(host "$OLD" "$W/o")
    if [ -z "$TOK5" ]; then
        fail=$((fail+1)); echo "  FAIL release $tag did not start hosting: $(cat "$W/host.log")"
    else
        "$AIS" -f "$W/a" --sync "http://127.0.0.1:$PORT" --token "$TOK5" --just shop >/dev/null 2>&1; r5=$?
        okeq "a tag join against release $tag hosting fails"    "1" "$r5"
        okeq "release $tag hosting: its private record stayed"  "" "$("$AIS" -f "$W/a" secret 2>/dev/null)"
        okeq "release $tag hosting: A's diary stayed"           "" "$("$OLD" -f "$W/o" diary 2>/dev/null)"
        stop_host
    fi
    # and the whole-index sync still works with the release, unchanged
    PORT=$((PORT + 1))
    TOK6=$(host "$OLD" "$W/o")
    if [ -z "$TOK6" ]; then
        fail=$((fail+1)); echo "  FAIL release $tag did not start hosting again: $(cat "$W/host.log")"
    else
        mkdir -p "$W/c"; "$AIS" -f "$W/c" -v 'from c' ctag >/dev/null 2>&1
        o6=$("$AIS" -f "$W/c" --sync "http://127.0.0.1:$PORT" --token "$TOK6" 2>&1)
        host_done
        ok "whole-index sync with release $tag still converges" "converged" "$o6"
        ok "and the release received the record" "from c" "$("$OLD" -f "$W/o" ctag 2>/dev/null)"
    fi
fi

echo "  ---- tagsync: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
