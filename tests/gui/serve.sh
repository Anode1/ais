#!/bin/sh
# serve.sh -- end-to-end tests of the `ais --serve` HTTP API. Starts the server
# HEADLESS (AIS_NO_OPEN=1) on a throwaway /tmp index and a high port, curls the
# endpoints, and tears it down. POSIX sh.
#
# Needs the ais binary, curl, and the crypto module (encrypt/reveal cases).
# Exit 0 = passed, 1 = a failure, 77 = SKIP (curl absent).
#
# Usage:  sh tests/gui/serve.sh [path-to-ais]      (default ./c/ais)

AIS=${1:-./c/ais}
case $AIS in /*) ;; *) AIS=$(cd "$(dirname "$AIS")" && pwd)/$(basename "$AIS") ;; esac

command -v curl >/dev/null 2>&1 || { echo "serve: curl not found -- SKIP"; exit 77; }

IDX=$(mktemp -d)
PORT=$(( 18000 + ($$ % 2000) ))
SRV=

# /api/store persists the chosen index to the REAL ~/.ais/config (ais_default_set),
# and this suite points it at temp dirs it then deletes: snapshot and restore it,
# the same guard tests/cli.sh uses around --default.
CFG="$HOME/.ais/config"
CFGBAK="$IDX.config.orig"; HADCFG=no
[ -f "$CFG" ] && { cp "$CFG" "$CFGBAK"; HADCFG=yes; }
restore_cfg() { if [ "$HADCFG" = yes ]; then cp "$CFGBAK" "$CFG"; else rm -f "$CFG"; fi
                rm -f "$CFGBAK"; }

cleanup() { [ -n "$SRV" ] && kill "$SRV" 2>/dev/null; restore_cfg; rm -rf "$IDX"; }
trap cleanup EXIT
trap 'cleanup; exit 130' INT
trap 'cleanup; exit 143' TERM HUP

pass=0; fail=0
ok()    { case "$3" in *"$2"*) pass=$((pass+1)); echo "  ok   $1";;
                       *) fail=$((fail+1)); echo "  FAIL $1 (want '$2', got '$3')";; esac; }
empty() { if [ -z "$2" ]; then pass=$((pass+1)); echo "  ok   $1";
          else fail=$((fail+1)); echo "  FAIL $1 (expected empty, got '$2')"; fi; }
no()    { case "$3" in *"$2"*) fail=$((fail+1)); echo "  FAIL $1 (did not want '$2', got '$3')";;
                       *) pass=$((pass+1)); echo "  ok   $1";; esac; }

"$AIS" -f "$IDX" --init >/dev/null 2>&1
AIS_NO_OPEN=1 "$AIS" -f "$IDX" --serve "$PORT" >/dev/null 2>&1 &
SRV=$!

B="http://127.0.0.1:$PORT"
i=0; while [ $i -lt 50 ]; do curl -s -o /dev/null "$B/" && break; i=$((i+1)); sleep 0.1; done
if ! curl -s -o /dev/null "$B/"; then echo "  FAIL server did not start on $PORT"; exit 1; fi

ok "put (plain)"   "saved 1"      "$(printf 'hello venice' | curl -s -X POST --data-binary @- "$B/api/put?keys=venice")"
ok "get (plain)"   "hello venice" "$(curl -s "$B/api/get?keys=venice")"

# same text again: one record (value is identity), restamped, keys attached --
# and the reply SAYS merged, or the missing second row reads as data loss
ok "put (same text) says merged"  "merged" "$(printf 'hello venice' | curl -s -X POST --data-binary @- "$B/api/put?keys=lagoon")"
ok "and it is still one record"   "1"      "$(curl -s "$B/api/get?keys=venice" | grep -c .)"
ok "with the new key attached"    "hello venice" "$(curl -s "$B/api/get?keys=lagoon")"
curl -s -X POST "$B/api/update?id=1&keys=-lagoon" >/dev/null   # keep the tag fixtures below as written

# --- keyset paging: /api/get and /api/tags page a large set with a cursor ---
# venice is id 1; seed three more under pgk (ids 2,3,4), ascending.
printf 'p one'   | curl -s -X POST --data-binary @- "$B/api/put?keys=pgk" >/dev/null
printf 'p two'   | curl -s -X POST --data-binary @- "$B/api/put?keys=pgk" >/dev/null
printf 'p three' | curl -s -X POST --data-binary @- "$B/api/put?keys=pgk" >/dev/null
GP1=$(curl -s "$B/api/get?keys=pgk&count=2")           # first page: ids 2,3
ok "get page 1 (count=2) has row one" "p one" "$GP1"
ok "get page 1 (count=2) has row two" "p two" "$GP1"
no "get page 1 stops at the page size" "p three" "$GP1"
GLAST=$(printf '%s\n' "$GP1" | sed '/^$/d' | tail -1 | cut -d'|' -f1)
GP2=$(curl -s "$B/api/get?keys=pgk&count=2&after=$GLAST")  # page 2: from the cursor
ok "get page 2 (after cursor) continues"   "p three" "$GP2"
no "get page 2 does not repeat page 1"     "p one"   "$GP2"
# tags: busiest first -> pgk (3) before venice (1); the cursor pages past pgk.
TG1=$(curl -s "$B/api/tags?count=1")
ok "tags page 1 (busiest first)"     "3|pgk"    "$TG1"
TG2=$(curl -s "$B/api/tags?count=1&afterc=3&afterk=pgk")
ok "tags page 2 (next after cursor)" "1|venice" "$TG2"
no "tags page 2 excludes page 1 key" "pgk"      "$TG2"
# clean the paging fixtures so later id/tag-count assertions stay as written
curl -s "$B/api/get?keys=pgk" | cut -d'|' -f1 | while read -r pid; do
  [ -n "$pid" ] && curl -s -X POST "$B/api/del?id=$pid" >/dev/null; done

# --- /api/tags?prefix=: the autocomplete's completions, busiest first ---------
# zeta x3, zebra x2, zinc x1, zoom x1: zeta/zebra share 'ze', zinc/zoom do not
for v in a b c; do printf "pz zeta $v" | curl -s -X POST --data-binary @- "$B/api/put?keys=zeta" >/dev/null; done
for v in a b;   do printf "pz zebra $v" | curl -s -X POST --data-binary @- "$B/api/put?keys=zebra" >/dev/null; done
printf 'pz zinc' | curl -s -X POST --data-binary @- "$B/api/put?keys=zinc" >/dev/null
printf 'pz zoom' | curl -s -X POST --data-binary @- "$B/api/put?keys=zoom" >/dev/null
ok "prefix ze: only the ze keys, busiest first" "3|zeta 2|zebra" "$(curl -s "$B/api/tags?prefix=ze&count=6" | tr '\n' ' ')"
ok "prefix z: spans different second letters"   "3|zeta 2|zebra 1|zinc 1|zoom" "$(curl -s "$B/api/tags?prefix=z&count=6" | tr '\n' ' ')"
ok "prefix ZE: uppercase matches"               "3|zeta 2|zebra" "$(curl -s "$B/api/tags?prefix=ZE&count=6" | tr '\n' ' ')"
empty "prefix zq: no keys, empty"               "$(curl -s "$B/api/tags?prefix=zq&count=6")"
ok "count=1: one row"                           "1" "$(curl -s "$B/api/tags?prefix=z&count=1" | grep -c .)"
ok "count=1: the busiest"                       "3|zeta" "$(curl -s "$B/api/tags?prefix=z&count=1")"
curl -s "$B/api/find?q=pz" | cut -d'|' -f1 | while read -r pid; do
  [ -n "$pid" ] && curl -s -X POST "$B/api/del?id=$pid" >/dev/null; done
empty "prefix fixtures removed"                 "$(curl -s "$B/api/tags?prefix=z&count=6")"

# --- CSRF: cross-origin browser calls to the API are refused ----------------
# A page's fetch sends Sec-Fetch-Site: cross-site or same-origin; curl sends none.
ok "csrf: cross-site GET refused"  "cross-origin request refused" \
   "$(curl -s -H 'Sec-Fetch-Site: cross-site' "$B/api/get?keys=venice")"
ok "csrf: cross-site sync/join refused (exfil vector)" "cross-origin request refused" \
   "$(printf 'http://x\nt' | curl -s -H 'Sec-Fetch-Site: cross-site' -X POST --data-binary @- "$B/api/sync/join")"
ok "csrf: cross-origin Origin refused" "cross-origin request refused" \
   "$(curl -s -H 'Origin: http://evil.example' "$B/api/get?keys=venice")"
ok "csrf: same-origin GET allowed"  "hello venice" \
   "$(curl -s -H 'Sec-Fetch-Site: same-origin' "$B/api/get?keys=venice")"
ok "csrf: direct-nav (none) allowed" "hello venice" \
   "$(curl -s -H 'Sec-Fetch-Site: none' "$B/api/get?keys=venice")"
no "csrf: the page itself is not gated" "refused" \
   "$(curl -s -H 'Sec-Fetch-Site: cross-site' "$B/")"

# --- Regression: split-packet POST -----------------------------------------
# A browser's fetch() sends the POST body in a separate TCP segment from the
# headers, which curl coalesces. SKIP if python3 is absent.
if command -v python3 >/dev/null 2>&1; then
  split_post() {   # split_post PATH BODY  ->  response body
    python3 - "$PORT" "$1" "$2" <<'PY'
import socket,sys,time
port,path,body=int(sys.argv[1]),sys.argv[2],sys.argv[3].encode()
s=socket.create_connection(('127.0.0.1',port))
s.sendall(("POST %s HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: %d\r\nConnection: close\r\n\r\n"
           %(path,len(body))).encode())
time.sleep(0.25)                 # the body lands in a LATER packet
s.sendall(body)
r=b""
while True:
    d=s.recv(4096)
    if not d: break
    r+=d
sys.stdout.write(r.decode('utf-8','replace').split('\r\n\r\n',1)[-1])
PY
  }
  ok "put  (split-packet body drained)"    "saved 1"      "$(split_post '/api/put?keys=split' 'delayed body')"
  ok "get  (split-packet value persisted)" "delayed body" "$(curl -s "$B/api/get?keys=split")"
  IDX2=$(mktemp -d); "$AIS" -f "$IDX2" --init >/dev/null 2>&1
  split_post '/api/store' "$IDX2" >/dev/null
  ok "store (split-packet path -> switched library)" "$IDX2" "$(curl -s "$B/api/where")"
  split_post '/api/store' "$IDX" >/dev/null     # switch back for the cases below
  rm -rf "$IDX2"
else
  echo "  note python3 absent -- SKIP split-packet regression"
fi

# --- Regression: /api/store took the body as a directory ---------------------
# ais_open CREATES what it is handed and ais_default_set then persists it into
# the REAL ~/.ais/config, so a fuzzer's body once became the user's default
# index and shadowed his home index from every directory. The body is checked
# before anything is opened.
SRVCWD=$(pwd)
CFGIDX=$(grep '^index ' "$CFG" 2>/dev/null)
CODE=$(printf 'rel-garbage' | curl -s -o /dev/null -w '%{http_code}' -X POST --data-binary @- "$B/api/store")
ok "store: a relative body is refused"          "400" "$CODE"
if [ -d "$SRVCWD/rel-garbage" ]; then
    fail=$((fail+1)); echo "  FAIL store: it created a directory in the server's cwd"
    rm -rf "$SRVCWD/rel-garbage"
else
    pass=$((pass+1)); echo "  ok   store: and created no directory in the server's cwd"
fi
ok "store: and the active index did not move"   "$IDX" "$(curl -s "$B/api/where")"
if [ "$CFGIDX" = "$(grep '^index ' "$CFG" 2>/dev/null)" ]; then
    pass=$((pass+1)); echo "  ok   store: and the config's index line is unchanged"
else
    fail=$((fail+1)); echo "  FAIL store: it rewrote the config's index line"
fi
CODE=$(printf '/tmp/ais-ctl\001x' | curl -s -o /dev/null -w '%{http_code}' -X POST --data-binary @- "$B/api/store")
ok "store: a control byte in the path is refused" "400" "$CODE"
CODE=$(printf '/etc/hostname' | curl -s -o /dev/null -w '%{http_code}' -X POST --data-binary @- "$B/api/store")
ok "store: a path that is not a directory is refused" "400" "$CODE"
CODE=$(printf '/no-such-parent-dir-here/idx' | curl -s -o /dev/null -w '%{http_code}' -X POST --data-binary @- "$B/api/store")
ok "store: an absent parent is refused"         "400" "$CODE"
# What the GUI does must still work: an existing directory, and a new one beside it.
IDX3=$(mktemp -d); "$AIS" -f "$IDX3" --init >/dev/null 2>&1
printf '%s' "$IDX3" | curl -s -X POST --data-binary @- "$B/api/store" >/dev/null
ok "store: an absolute existing directory still switches" "$IDX3" "$(curl -s "$B/api/where")"
printf '%s' "$IDX3/fresh" | curl -s -X POST --data-binary @- "$B/api/store" >/dev/null
ok "store: a new directory under an existing parent still starts one" "$IDX3/fresh" \
   "$(curl -s "$B/api/where")"
printf '%s' "$IDX" | curl -s -X POST --data-binary @- "$B/api/store" >/dev/null
ok "store: and it switches back"                "$IDX" "$(curl -s "$B/api/where")"
rm -rf "$IDX3"

# --- Regression: oversized POST body -> 413, never a truncated silent save ----
# A body past the ~64KB request buffer must be drained and answered 413, storing
# nothing; an unread tail RSTs the socket on close. curl-only, no python needed.
BIGF=$(mktemp)
if command -v python3 >/dev/null 2>&1; then python3 -c "open('$BIGF','w').write('A'*100000)"
else awk 'BEGIN{for(i=0;i<100000;i++)printf "A"}' > "$BIGF"; fi
CODE=$(curl -s -o /dev/null -w '%{http_code}' -m 6 --data-binary @"$BIGF" "$B/api/put?keys=huge")
ok    "oversized body rejected (413, not a truncated save)" "413" "$CODE"
empty "oversized body stored nothing"                       "$(curl -s "$B/api/get?keys=huge")"
rm -f "$BIGF"

# --- Regression: header block split across TCP segments ------------------------
# The server must read until the header terminator: Content-Length parsed from
# the first read alone leaves body_len=0 and saves nothing.
if command -v python3 >/dev/null 2>&1; then
  split_header() {  # split_header PATH BODY  ->  response body
    python3 - "$PORT" "$1" "$2" <<'PY'
import socket,sys,time
port,path,body=int(sys.argv[1]),sys.argv[2],sys.argv[3].encode()
req=("POST %s HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: %d\r\nConnection: close\r\n\r\n"
     %(path,len(body))).encode()+body
s=socket.create_connection(('127.0.0.1',port))
s.sendall(req[:15]); time.sleep(0.25); s.sendall(req[15:])   # split INSIDE the headers
r=b""
while True:
    d=s.recv(4096)
    if not d: break
    r+=d
sys.stdout.write(r.decode('utf-8','replace').split('\r\n\r\n',1)[-1])
PY
  }
  ok "put  (split-header block reassembled)"  "saved 1"    "$(split_header '/api/put?keys=hsplit' 'headerbody')"
  ok "get  (split-header value persisted)"    "headerbody" "$(curl -s "$B/api/get?keys=hsplit")"
else
  echo "  note python3 absent -- SKIP split-header regression"
fi

# encrypt save: body is "passphrase\nvalue", ?enc=1
ok "put (encrypted)" "saved 1"    "$(printf 'pw123\ns3cr3t-token' | curl -s -X POST --data-binary @- "$B/api/put?keys=gmail&enc=1")"
MARKED=$(curl -s "$B/api/get?keys=gmail" | sed 's/^[0-9]*|//')
ok "stored opaque (aisc:)" "aisc:" "$MARKED"

ok    "reveal (right passphrase)" "s3cr3t-token" "$(printf 'pw123\n%s' "$MARKED" | curl -s -X POST --data-binary @- "$B/api/reveal")"
empty "reveal (wrong passphrase fails closed)"   "$(printf 'nope\n%s'  "$MARKED" | curl -s -X POST --data-binary @- "$B/api/reveal")"

# Editing a locked note: ?enc=1 puts the password line first, and the new text is
# locked under it. The reply's second line is the new marker.
GID=$(curl -s "$B/api/get?keys=gmail" | cut -d'|' -f1)
BADPW=$(printf 'nope\n%s\nnew text' "$MARKED" | curl -s -w '\n%{http_code}' -X POST --data-binary @- "$B/api/setvalue?id=$GID&enc=1")
ok "edit locked (wrong password) is 400"      "400" "$BADPW"
ok "and says so"                              "Wrong password. Try again." "$BADPW"
ok "and leaves the note as it was"            "$MARKED" "$(curl -s "$B/api/get?keys=gmail")"
ok "a clear text over a locked one is 400"    "400" "$(printf '%s\nin the clear' "$MARKED" | curl -s -w '\n%{http_code}' -X POST --data-binary @- "$B/api/setvalue?id=$GID")"
PLN=$(curl -s -X POST --data-binary 'an ordinary note' "$B/api/put?keys=plainnote" | grep -o '[0-9][0-9]*' | head -1)
ok "a text that would read as a locked note is 400" "400" "$(printf 'an ordinary note\naisc:abc' | curl -s -w '\n%{http_code}' -X POST --data-binary @- "$B/api/setvalue?id=$PLN")"
ok "and the note is still locked"             "$MARKED" "$(curl -s "$B/api/get?keys=gmail")"
MARK2=$(printf 'pw123\n%s\nnew text\nline two' "$MARKED" | curl -s -X POST --data-binary @- "$B/api/setvalue?id=$GID&enc=1" | sed -n 2p)
ok "edit locked replies with the new marker"  "aisc:" "$MARK2"
ok "the same record holds it"                 "$GID|$MARK2" "$(curl -s "$B/api/get?keys=gmail")"
[ "$(printf 'pw123\n%s' "$MARK2" | curl -s -X POST --data-binary @- "$B/api/reveal")" = "new text
line two" ] && T=same || T=differs
ok "and it opens with the same password, lines kept" "same" "$T"
LONG=$(awk 'BEGIN{for(i=0;i<6001;i++)printf "s"}')
ok "edit locked past 6000 bytes is 413"       "413" "$(printf 'pw123\n%s\n%s' "$MARK2" "$LONG" | curl -s -w '\n%{http_code}' -X POST --data-binary @- "$B/api/setvalue?id=$GID&enc=1")"

# The inline cap (AIS_SECRET_INLINE_MAX): 6000 bytes seal into the 8 KB buffer,
# 6001 are refused with the app's sentence as a 413, storing nothing. Before
# this the page showed "check AIS is still running" for a server that answered.
SIX=$(awk 'BEGIN{for(i=0;i<6000;i++)printf "s"}')
ok "put (encrypted, 6000 bytes fits)" "saved 1" "$(printf 'pw123\n%s' "$SIX" | curl -s -X POST --data-binary @- "$B/api/put?keys=sixk&enc=1")"
OVER=$(printf 'pw123\n%sX' "$SIX" | curl -s -w '\n%{http_code}' -X POST --data-binary @- "$B/api/put?keys=sixk1&enc=1")
ok "put (encrypted, 6001 bytes) is 413"           "413" "$OVER"
ok "and says what a locked note holds"            "A locked note holds about 6000 letters" "$OVER"
empty "and stored nothing under that tag"         "$(curl -s "$B/api/get?keys=sixk1")"
# an empty password locks nothing: refused with the page's sentence, not sealed
NOPW=$(printf '\nsecret-under-no-password' | curl -s -w '\n%{http_code}' -X POST --data-binary @- "$B/api/put?keys=nopw&enc=1")
ok "put (encrypted, empty password) is 400"       "400" "$NOPW"
ok "and says to enter a password"                 "Enter a password to lock it." "$NOPW"
empty "and stored nothing under that tag"         "$(curl -s "$B/api/get?keys=nopw")"

# --- LAN sync (Host / Join), mirroring the mobile Sync feature -------------
# The page carries the Sync controls (the sheet, the QR encoder, the routes).
PAGE=$(curl -s "$B/")
ok "page: sync control"      "syncbtn"                   "$PAGE"
ok "page: sync sheet title"  "Sync &amp; backup"  "$PAGE"
ok "page: host label"        "synchostbtn"               "$PAGE"
ok "page: join label"        "syncjoinbtn"               "$PAGE"
ok "page: QR encoder (pure JS, no server dep)" "function qrGen" "$PAGE"
# Get AIS on the other device opens a README heading: renamed, or without a
# store, the code in every installed app leads nowhere.
ok "page: the download link" "github.com/Anode1/ais#download" "$PAGE"
DL=$(sed -n '/^## Download$/,/^## /p' "$(dirname "$0")/../../README.md")
ok "README: Download names Google Play"  "play.google.com/store/apps/details?id=com.aisindex.ais" "$DL"
ok "README: Download names the App Store" "apps.apple.com/app/ais-index/id6820540879" "$DL"
# Run the encoder and compare against a decodable golden: grepping for the
# function name passes a malformed QR no phone can scan. Needs node.
if command -v node >/dev/null 2>&1; then
  printf '%s' "$PAGE" > "$IDX/_page.html"
  ok "QR encoder output matches decodable golden" "MATCH" \
     "$(node "$(dirname "$0")/qr-check.js" "$IDX/_page.html" "$(dirname "$0")/qr.golden" 2>&1)"
else
  echo "  note node absent -- SKIP QR golden decode check"
fi

# Join: a malformed address is rejected as "bad url" (no network touched).
ok "join (bad url)" "bad url" "$(printf 'notaurl' | curl -s -X POST --data-binary @- "$B/api/sync/join")"
# Join: an address outside the private networks is answered "not local" with
# nothing sent; ?far=1 (the page, after asking) goes on to connect.
ok "join (public address) asks first" "not local" \
   "$(printf 'http://203.0.113.5:8766\nt' | curl -s -X POST --data-binary @- "$B/api/sync/join")"
ok "join (public name) asks first" "not local" \
   "$(printf 'http://example.invalid:8766\nt' | curl -s -X POST --data-binary @- "$B/api/sync/join")"
ok "join (far=1) goes on to connect" "could not connect" \
   "$(printf 'http://example.invalid:8766\nt' | curl -s -X POST --data-binary @- "$B/api/sync/join?far=1")"

# Host: fork a child that serves one peer; the route returns "http://ip:port" and
# a 32-hex token at once, never blocking the single-threaded HTTP loop. Port 8766
# (AIS_SYNC_PORT) may still be held by a host child from a prior run, so the live
# host<->join case runs only when status reaches "waiting".
HOST=$(curl -s -X POST "$B/api/sync/host")
HURL=$(printf '%s' "$HOST" | sed -n 1p)
HTOK=$(printf '%s' "$HOST" | sed -n 2p)
ok "host (url returned)"   "http://"  "$HURL"
case $HTOK in
  ????????????????????????????????) pass=$((pass+1)); echo "  ok   host (32-hex token)";;
  *) fail=$((fail+1)); echo "  FAIL host (32-hex token) (got '$HTOK')";;
esac
STAT=$(curl -s "$B/api/sync/status")
case $STAT in
  *waiting*)
    # a peer joins on loopback with the host's token: both routes report success
    ok "host (status waiting)" "waiting" "$STAT"
    ok "second host rejected (409, one at a time)" "409" \
       "$(curl -s -o /dev/null -w '%{http_code}' -X POST "$B/api/sync/host")"
    JOINED=$(printf 'http://127.0.0.1:8766\n%s' "$HTOK" | curl -s -X POST --data-binary @- "$B/api/sync/join")
    ok "join (loopback, right token) merged" "merged" "$JOINED"
    i=0; ST=; while [ $i -lt 10 ]; do ST=$(curl -s "$B/api/sync/status"); case $ST in *synced*|*timeout*) break;; esac; i=$((i+1)); sleep 0.3; done
    ok "host (status synced after a peer joined)" "synced" "$ST"
    ;;
  *)
    echo "  note host could not bind 8766 (a prior host child still holds it) -- skipping live host<->join"
    # still assert the join-unreachable contract against a dead port
    ok "join (unreachable / wrong token)" "could not connect" \
       "$(printf 'http://127.0.0.1:1\n%s' "$HTOK" | curl -s -X POST --data-binary @- "$B/api/sync/join")"
    ;;
esac

# --- tag sync: one tag's records, over the same Host / Join ------------------
printf 'tag item one' | curl -s -X POST --data-binary @- "$B/api/put?keys=tsync" >/dev/null
printf 'tag item two' | curl -s -X POST --data-binary @- "$B/api/put?keys=tsync%20other" >/dev/null
ok "sync/local: a private address"  "local"   "$(curl -s "$B/api/sync/local?url=http://192.168.1.5:8766")"
ok "sync/local: a public address"   "far"     "$(curl -s "$B/api/sync/local?url=http://203.0.113.5:8766")"
ok "sync/local: no address"         "bad url" "$(curl -s "$B/api/sync/local?url=http://")"
ok "tag-count: records and locked"            "2 0" "$(curl -s "$B/api/tag-count?tag=tsync")"
ok "tag-count: an unused tag counts nothing"  "0 0" "$(curl -s "$B/api/tag-count?tag=nosuchtag")"
ok "tag-count: a due tag is 400"              "400" \
   "$(curl -s -o /dev/null -w '%{http_code}' "$B/api/tag-count?tag=due:2028-11")"
ok "tag-count: two words are 400"             "400" \
   "$(curl -s -o /dev/null -w '%{http_code}' "$B/api/tag-count?tag=two%20words")"
ok "tag host: a bad tag is 400, nothing starts" "400" \
   "$(curl -s -o /dev/null -w '%{http_code}' -X POST "$B/api/sync/host?tag=a,b")"
ok "tag join: a bad tag is 400"               "bad tag" \
   "$(printf 'http://127.0.0.1:8766\nt' | curl -s -X POST --data-binary @- "$B/api/sync/join?tag=due:2028")"
ok "tag join: a public address still asks first" "not local" \
   "$(printf 'http://203.0.113.5:8766\nt' | curl -s -X POST --data-binary @- "$B/api/sync/join?tag=tsync")"
i=0; while [ $i -lt 20 ]; do case $(curl -s "$B/api/sync/status") in *waiting*) sleep 0.3;; *) break;; esac; i=$((i+1)); done
THOST=$(curl -s -X POST "$B/api/sync/host?tag=tsync")
TTOK=$(printf '%s' "$THOST" | sed -n 2p)
case $(curl -s "$B/api/sync/status") in
  *waiting*)
    # a whole-index join against the tag host: the handshake fails, the host stays up
    ok "tag host: a whole-index join is refused" "could not connect or wrong token" \
       "$(printf 'http://127.0.0.1:8766\n%s' "$TTOK" | curl -s -X POST --data-binary @- "$B/api/sync/join")"
    ok "tag host: a join naming another tag is refused" "could not connect or wrong token" \
       "$(printf 'http://127.0.0.1:8766\n%s' "$TTOK" | curl -s -X POST --data-binary @- "$B/api/sync/join?tag=other")"
    ok "tag join: the same tag merges and reports the counts" "merged 2 0 0" \
       "$(printf 'http://127.0.0.1:8766\n%s' "$TTOK" | curl -s -X POST --data-binary @- "$B/api/sync/join?tag=tsync")"
    i=0; ST=; while [ $i -lt 10 ]; do ST=$(curl -s "$B/api/sync/status"); case $ST in *synced*|*timeout*) break;; esac; i=$((i+1)); sleep 0.3; done
    ok "tag host: status carries the counts"  "synced 2 0 0" "$ST"
    ;;
  *)
    echo "  note tag host could not bind 8766 -- skipping the live tag host<->join"
    ;;
esac
# reap any host child we started so it does not linger on 8766
for p in $(command -v ss >/dev/null 2>&1 && ss -ltnp 2>/dev/null | grep ':8766 ' | grep -o 'pid=[0-9]*' | cut -d= -f2 | sort -u); do kill "$p" 2>/dev/null; done

# --- the two tag-level operations the Tags view offers -------------------
# One keystroke apart in the UI and opposite in consequence: untag destroys nothing.
printf 'u one' | curl -s -X POST --data-binary @- "$B/api/put?keys=utag+ukeep" >/dev/null
printf 'u two' | curl -s -X POST --data-binary @- "$B/api/put?keys=utag" >/dev/null
ok "untag: reports how many it detached" "untagged 2" \
   "$(curl -s -X POST "$B/api/untag?keys=utag")"
empty "untag: the tag is gone"           "$(curl -s "$B/api/get?keys=utag")"
ok "untag: the record kept its other tag" "u one" "$(curl -s "$B/api/get?keys=ukeep")"
# the record whose ONLY key was untagged is still in the index, just unfiled
ok "untag: the unfiled record survives"  "u two" "$(curl -s "$B/api/timeline?count=50")"
ok "untag: an unused tag is a no-op"     "untagged 0" \
   "$(curl -s -X POST "$B/api/untag?keys=nosuchtag")"
ok "untag: an empty tag is refused"      "400" \
   "$(curl -s -o /dev/null -w '%{http_code}' -X POST "$B/api/untag?keys=")"

printf 'd one' | curl -s -X POST --data-binary @- "$B/api/put?keys=dtag+dkeep" >/dev/null
printf 'd two' | curl -s -X POST --data-binary @- "$B/api/put?keys=dtag" >/dev/null
ok "del-under: reports how many records it deleted" "deleted 2" \
   "$(curl -s -X POST "$B/api/del-under?keys=dtag")"
empty "del-under: the tag is gone"       "$(curl -s "$B/api/get?keys=dtag")"
# the difference that matters: the RECORD went, so it is gone from its OTHER tag too
empty "del-under: and gone from its other tag too" "$(curl -s "$B/api/get?keys=dkeep")"
# both take ONE tag, not the whitespace-separated list the other endpoints take:
# key_encode would fold "a b" to "a_b" and answer 200 for a tag that cannot exist
ok "untag: a multi-key value is refused"  "400" \
   "$(curl -s -o /dev/null -w '%{http_code}' -X POST "$B/api/untag?keys=aa+bb")"
ok "del-under: a multi-key value is refused" "400" \
   "$(curl -s -o /dev/null -w '%{http_code}' -X POST "$B/api/del-under?keys=aa+bb")"

# --- rename a tag: the records move, a bad name changes nothing ------------
printf 'r one' | curl -s -X POST --data-binary @- "$B/api/put?keys=rold+rkeep" >/dev/null
printf 'r two' | curl -s -X POST --data-binary @- "$B/api/put?keys=rold" >/dev/null
ok "rename-tag: a name with a comma is refused" "400" \
   "$(curl -s -o /dev/null -w '%{http_code}' -X POST "$B/api/rename-tag?keys=rold&to=a%2Cb")"
ok "rename-tag: no new name is refused" "400" \
   "$(curl -s -o /dev/null -w '%{http_code}' -X POST "$B/api/rename-tag?keys=rold")"
ok "rename-tag: the refused names changed nothing" "r two" "$(curl -s "$B/api/get?keys=rold")"
ok "rename-tag: reports how many records moved" "renamed 2" \
   "$(curl -s -X POST "$B/api/rename-tag?keys=rold&to=rnew")"
empty "rename-tag: the old tag is gone" "$(curl -s "$B/api/get?keys=rold")"
ok "rename-tag: the new tag finds the record" "r two" "$(curl -s "$B/api/get?keys=rnew")"
ok "rename-tag: the record kept its other tag" "r one" "$(curl -s "$B/api/get?keys=rkeep+rnew")"

# --- synonyms: a search asks for them, a delete preview does not -----------
printf 's one' | curl -s -X POST --data-binary @- "$B/api/put?keys=sp" >/dev/null
printf 's two' | curl -s -X POST --data-binary @- "$B/api/put?keys=spword" >/dev/null
ok "synonym: added" "done" "$(curl -s -X POST "$B/api/synonym?keys=spword&to=sp")"
ok "synonym: listed" "sp spword" "$(curl -s "$B/api/synonyms")"
ok "synonym: a search by one finds the other's record" "s two" "$(curl -s "$B/api/get?keys=sp&syn=1")"
ok "synonym: and its tags line" "|spword|s two" "$(curl -s "$B/api/get?keys=sp&syn=1&meta=1")"
no "synonym: without syn=1 the tag is exact" "s two" "$(curl -s "$B/api/get?keys=sp")"
ok "synonym: the project's Recent has both" "s two" "$(curl -s "$B/api/timeline?key=sp&count=50")"
ok "synonym: and a text search in it" "s two" "$(curl -s "$B/api/find?q=s+two&key=sp")"
ok "synonym: and the text says why" "not two tags" "$(curl -s -X POST "$B/api/synonym?keys=sp&to=SP")"
ok "synonym: a tag without one is done too" "done" "$(curl -s -X POST "$B/api/del-synonym?keys=nosuch")"
ok "synonym: one tag twice is refused" "400" \
   "$(curl -s -o /dev/null -w '%{http_code}' -X POST "$B/api/synonym?keys=sp&to=SP")"
curl -s -X POST "$B/api/del-under?keys=sp" >/dev/null
ok "synonym: delete-under keeps the other's record" "s two" "$(curl -s "$B/api/get?keys=spword")"
curl -s -X POST "$B/api/del-synonym?keys=sp" >/dev/null
empty "synonym: removed" "$(curl -s "$B/api/synonyms")"

# --- delete a list of ids: what "Delete all these items" sends -------------
printf 'g one' | curl -s -X POST --data-binary @- "$B/api/put?keys=gtag" >/dev/null
printf 'g two' | curl -s -X POST --data-binary @- "$B/api/put?keys=gtag" >/dev/null
printf 'g three' | curl -s -X POST --data-binary @- "$B/api/put?keys=gtag" >/dev/null
gids=$(curl -s "$B/api/get?keys=gtag" | cut -d'|' -f1)
g1=$(echo "$gids" | sed -n 1p); g2=$(echo "$gids" | sed -n 2p)
ok "del-ids: counts the live records that went; a dead and an unknown id are passed over" "deleted 2" \
   "$(printf '%s\n%s\n%s 99999999\n' "$g1" "$g2" "$g1" | curl -s -X POST --data-binary @- "$B/api/del-ids")"
ok "del-ids: the record not named stays" "g three" "$(curl -s "$B/api/get?keys=gtag")"
case "$(curl -s "$B/api/get?keys=gtag")" in
    *"g one"*|*"g two"*) echo "  FAIL del-ids: a named record is still there"; fail=$((fail+1)) ;;
    *) echo "  ok   del-ids: the named records are gone"; pass=$((pass+1)) ;;
esac
ok "del-ids: an empty body deletes nothing" "deleted 0" \
   "$(printf '' | curl -s -X POST --data-binary @- "$B/api/del-ids")"
ok "del-ids: text is not an id" "deleted 0" \
   "$(printf 'all' | curl -s -X POST --data-binary @- "$B/api/del-ids")"
ok "del-ids: a number with letters after it is not an id" "deleted 0" \
   "$(printf '%sabc' "$(curl -s "$B/api/get?keys=gtag" | cut -d'|' -f1 | sed -n 1p)" | curl -s -X POST --data-binary @- "$B/api/del-ids")"
ok "del-ids: and that record is still there" "g three" "$(curl -s "$B/api/get?keys=gtag")"

# --- /api/get?meta=1: each row carries its live tags, busiest tag first -----
# The page reads them in one pass for the whole page; a detached tag and a
# deleted row must not show, and a page over 512 rows takes the per-row path.
printf 'm one' | curl -s -X POST --data-binary @- "$B/api/put?keys=mtag+Mzed+m%2Fx" >/dev/null
printf 'm two' | curl -s -X POST --data-binary @- "$B/api/put?keys=mtag+mgone" >/dev/null
printf 'm three' | curl -s -X POST --data-binary @- "$B/api/put?keys=mtag" >/dev/null
m2=$(curl -s "$B/api/get?keys=mtag" | grep 'm two' | cut -d'|' -f1)
curl -s -X POST "$B/api/update?id=$m2&keys=-mgone+madded" >/dev/null
m3=$(curl -s "$B/api/get?keys=mtag" | grep 'm three' | cut -d'|' -f1)
printf '%s' "$m3" | curl -s -X POST --data-binary @- "$B/api/del-ids" >/dev/null
mm=$(curl -s "$B/api/get?keys=mtag&meta=1&count=100")
ok "meta: a row carries its tags, the busiest first, in their filed form" "|mtag m_x mzed|m one" "$mm"
ok "meta: an attached tag shows and a detached one does not" "|mtag madded|m two" "$mm"
no "meta: a deleted row is not listed" "m three" "$mm"
ok "meta: the unpaged list gives the same lines" "$mm" "$(curl -s "$B/api/get?keys=mtag&meta=1")"

# --- the timeline's date range: ?to= is shared with rename-tag and must still filter
empty "timeline: to= before every record gives nothing" \
   "$(curl -s "$B/api/timeline?count=10&to=2001-01-01")"
ok "timeline: to= after every record gives rows" "g three" \
   "$(curl -s "$B/api/timeline?count=200&to=2999-01-01")"
empty "timeline: from= after every record gives nothing" \
   "$(curl -s "$B/api/timeline?count=10&from=2999-01-01")"
# /api/del-under shreds encrypted blobs before tombstoning, as /api/del and the
# CLI do. The blob reference is written by hand, so no crypto module is needed.
mkdir -p "$IDX/blobs"
printf 'AIS-CR1\0ciphertext' > "$IDX/blobs/w1.aisc"
printf 'AIS-CR1\0ciphertext' > "$IDX/blobs/w2.aisc"
printf 'aisc:@blobs/w1.aisc' | curl -s -X POST --data-binary @- "$B/api/put?keys=shk" >/dev/null
printf 'aisc:@blobs/w2.aisc' | curl -s -X POST --data-binary @- "$B/api/put?keys=shkeep" >/dev/null
curl -s -X POST "$B/api/del-under?keys=shk" >/dev/null
ok "del-under: the deleted record's blob was shredded" "0" \
   "$([ -e "$IDX/blobs/w1.aisc" ] && echo 1 || echo 0)"
ok "del-under: an unrelated blob is untouched"        "1" \
   "$([ -e "$IDX/blobs/w2.aisc" ] && echo 1 || echo 0)"

ok "del-under: an empty tag is refused"  "400" \
   "$(curl -s -o /dev/null -w '%{http_code}' -X POST "$B/api/del-under?keys=")"

# --- compaction from the GUI: a phone has no CLI ---------------------------
printf 'to be deleted' | curl -s -X POST --data-binary @- "$B/api/put?keys=cmpk" >/dev/null
printf 'to be kept'    | curl -s -X POST --data-binary @- "$B/api/put?keys=cmpkeep" >/dev/null
delid=$(curl -s "$B/api/get?keys=cmpk" | head -1 | cut -d'|' -f1)
ok "del: a live id is deleted"                 "deleted" "$(curl -s -X POST "$B/api/del?id=$delid")"
ok "del: the same id again is 404"             "404" \
   "$(curl -s -o /dev/null -w '%{http_code}' -X POST "$B/api/del?id=$delid")"
ok "del: and the body names the id"            "no record $delid" "$(curl -s -X POST "$B/api/del?id=$delid")"
ok "del: an id never issued is 404"            "404" \
   "$(curl -s -o /dev/null -w '%{http_code}' -X POST "$B/api/del?id=999999")"
ok "del: a missing id is still 400"            "400" \
   "$(curl -s -o /dev/null -w '%{http_code}' -X POST "$B/api/del?id=abc")"
# earlier cases in this file already deleted things, so assert "some", not "one"
okd=$(curl -s "$B/api/stats" | grep -c 'deleted: [1-9]')
okeq2() { if [ "$2" = "$3" ]; then pass=$((pass+1)); echo "  ok   $1"; else fail=$((fail+1)); echo "  FAIL $1 (want '$2', got '$3')"; fi; }
okeq2 "stats: reports what clean-up would reclaim" "1" "$okd"
# a browser cannot run `ais --version`; see doc/dev/VERSIONING.md
ver=$(curl -s "$B/api/version")
ok "version: reports the engine version"      "engine: " "$ver"
ok "version: reports the on-disk format"      "format: v" "$ver"
ok "compact: reclaims from the GUI"             "cleaned"    "$(curl -s -X POST "$B/api/compact")"
empty "compact: the deleted record is gone"     "$(curl -s "$B/api/get?keys=cmpk")"
ok "compact: the live record survives"          "to be kept" "$(curl -s "$B/api/get?keys=cmpkeep")"
# and the privacy variant, which a phone user cannot reach any other way
printf 'secret-ish' | curl -s -X POST --data-binary @- "$B/api/put?keys=cmpf" >/dev/null
fid=$(curl -s "$B/api/get?keys=cmpf" | head -1 | cut -d'|' -f1)
curl -s -X POST "$B/api/del?id=$fid" >/dev/null
ok "compact: forget=1 also drops the delete facts" "cleaned and forgotten" \
   "$(curl -s -X POST "$B/api/compact?forget=1")"
okno() { case "$3" in *"$2"*) fail=$((fail+1)); echo "  FAIL $1";; *) pass=$((pass+1)); echo "  ok   $1";; esac; }
okno "compact: nothing is left to test a guess against" "cmpf" "$(cat "$IDX/tomb" 2>/dev/null)"

# --- folder sync over HTTP: each refusal names its own cause, and force=1 (the
#     page's "Sync with it anyway") really reaches the engine.
FS="${TMPDIR:-/tmp}/ais_serve_fld.$$"
rm -rf "$FS"
ok "sync-folder: a missing folder is named"  "no such folder" \
   "$(curl -s -X POST --data-binary "$FS" "$B/api/sync-folder")"
printf 'x' > "$FS"
ok "sync-folder: a file is named"            "not a folder" \
   "$(curl -s -X POST --data-binary "$FS" "$B/api/sync-folder")"
rm -f "$FS"; mkdir -p "$FS"
ok "sync-folder: an existing folder syncs"   "synced" \
   "$(curl -s -X POST --data-binary "$FS" "$B/api/sync-folder")"
rm -f "$FS"/*.aisb
ok "sync-folder: a remembered folder gone empty is refused" "folder empty" \
   "$(curl -s -X POST --data-binary "$FS" "$B/api/sync-folder")"
ok "sync-folder: and force=1 accepts it (the page's Sync anyway)" "synced" \
   "$(curl -s -X POST --data-binary "$FS" "$B/api/sync-folder?force=1")"
rm -rf "$FS"

# --- /api/del: the GUI's delete, asserted for its effect ---------------------
#     Elsewhere it is only ever setup, so every use would pass if del were a no-op.
printf 'delete me' | curl -s -X POST --data-binary @- "$B/api/put?keys=delk" >/dev/null
printf 'keep me'   | curl -s -X POST --data-binary @- "$B/api/put?keys=delkeep" >/dev/null
did=$(curl -s "$B/api/get?keys=delk" | head -1 | cut -d'|' -f1)
ok    "del: the record is there before"       "delete me" "$(curl -s "$B/api/get?keys=delk")"
ok    "del: reports what it removed"          "deleted"   "$(curl -s -X POST "$B/api/del?id=$did")"
empty "del: and the record is really gone"    "$(curl -s "$B/api/get?keys=delk")"
ok    "del: the neighbour is untouched"       "keep me"   "$(curl -s "$B/api/get?keys=delkeep")"
# Deleting an already-gone id is 404 "no record N", matching `ais -y --del
# <gone-id>` (nothing to delete, exit 1), so a wrong id never reports success;
# the page's delete does not read the reply, so a double-tap raises nothing.
ok    "del: a second delete is 404, nothing to delete" "no record $did" \
      "$(curl -s -X POST "$B/api/del?id=$did")"
ok    "del: and the CLI agrees, so the front ends match" "nothing to delete: no record $did" \
      "$("$AIS" -f "$IDX" -y --del "$did" 2>&1)"

# --- the bundle endpoints: "Export to a file" / "Import from a file" ---------
#     import-bundle carries a special case in the request reader: it is the one
#     route allowed to arrive in a later packet.
BND=$(curl -s "$B/api/export-bundle")
ok "export-bundle: serves the A| merge stream"     "A|"           "$BND"
# the filename is a contract: the Flutter save dialog and its .aisb type group
# key off it, so a change here silently breaks Export on the phone.
ok "export-bundle: offers it as a .aisb attachment" 'filename="ais-export.aisb"' \
   "$(curl -s -D - -o /dev/null "$B/api/export-bundle")"

# a bundle from "another device" must merge in and be readable afterwards
printf 'A|2020-01-01T00:00:00Z|restored|http://from-a-backup\n' > "$IDX/in.aisb"
curl -s -X POST --data-binary @"$IDX/in.aisb" "$B/api/import-bundle" >/dev/null
ok "import-bundle: the record is queryable after"  "http://from-a-backup" \
   "$(curl -s "$B/api/get?keys=restored")"
ok "bundle: what came in goes back out"            "http://from-a-backup" \
   "$(curl -s "$B/api/export-bundle")"
# importing the same bundle twice must not duplicate it
curl -s -X POST --data-binary @"$IDX/in.aisb" "$B/api/import-bundle" >/dev/null
ok "import-bundle: re-importing does not duplicate" "1" \
   "$(curl -s "$B/api/export-bundle" | grep -c 'from-a-backup')"
# a write route reachable cross-site would let any page silently seed the index
ok "csrf: cross-site import-bundle refused"        "cross-origin request refused" \
   "$(curl -s -H 'Sec-Fetch-Site: cross-site' -X POST --data-binary @"$IDX/in.aisb" \
        "$B/api/import-bundle")"

# --- /api/import-links: "Import bookmarks" (a Pocket CSV, a bookmarks HTML) ---
#     the second route allowed to arrive in a later packet; it streams the body
#     into a temp file and runs the links importer (c/import.c).
printf '\357\273\277title,url,time_added,tags,status\r\n"Pie, baked",https://pie.example/,1690000000,recipes|baking,unread\r\n,https://nolink.example/x y,1,,unread\r\n' > "$IDX/pocket.csv"
ok "import-links: pocket csv reports the counts"   "imported 1 skipped 1" \
   "$(curl -s -X POST --data-binary @"$IDX/pocket.csv" "$B/api/import-links")"
ok "import-links: the link recalls under its tag"  "https://pie.example/ Pie, baked" \
   "$(curl -s "$B/api/get?keys=baking")"
ok "import-links: and under the pocket marker"     "pie.example" \
   "$(curl -s "$B/api/get?keys=pocket")"
printf '<!DOCTYPE NETSCAPE-Bookmark-file-1>\n<DL><p>\n<DT><A HREF="https://bread.example/" TAGS="rye,sourdough">Bread</A>\n</DL><p>\n' > "$IDX/bm.html"
ok "import-links: bookmarks html, TAGS become keys" "https://bread.example/ Bread" \
   "$(curl -s -X POST --data-binary @"$IDX/bm.html" "$B/api/import-links" >/dev/null; curl -s "$B/api/get?keys=sourdough")"
ok "import-links: a csv with no url column is 400"  "no url column" \
   "$(printf 'name,age\nbob,3\n' | curl -s -X POST --data-binary @- "$B/api/import-links")"
ok "import-links: a zip is told to extract"         "a zip" \
   "$(printf 'PK\003\004rest' | curl -s -X POST --data-binary @- "$B/api/import-links")"
ok "import-links: an empty body is a bad upload"    "bad upload" \
   "$(curl -s -X POST -H 'Content-Length: 0' "$B/api/import-links")"
# a body bigger than the request buffer must stream in whole, not be 413'd
awk 'BEGIN{print "title,url,time_added,tags,status"; for(i=0;i<3000;i++) printf "row %d,https://big.example/%d,1690000000,bulk,unread\n", i, i}' > "$IDX/big.csv"
ok "import-links: a 150 KB upload streams in whole" "imported 3000 skipped 0" \
   "$(curl -s -X POST --data-binary @"$IDX/big.csv" "$B/api/import-links")"
ok "csrf: cross-site import-links refused"          "cross-origin request refused" \
   "$(curl -s -H 'Sec-Fetch-Site: cross-site' -X POST --data-binary @"$IDX/pocket.csv" \
        "$B/api/import-links")"
# the large-body exemption keys off the request line: a /api/put whose VALUE names
# the route still gets the 413 instead of a truncated save
ok "put: a value naming /api/import-links still 413s when oversized" "413" \
   "$(head -c 80000 /dev/zero | tr '\0' 'x' | { printf 'see /api/import-links '; cat; } | \
      curl -s -o /dev/null -w '%{http_code}' -X POST --data-binary @- "$B/api/put?keys=oversize")"


# --- /api/due: the records under an elapsed due: key, seeded through the CLI ---
"$AIS" -f "$IDX" -v "flush the tank" tank due:2020 >/dev/null 2>&1
"$AIS" -f "$IDX" -v "service the boat" boat due:2099 >/dev/null 2>&1
ok "due: a record under an elapsed due key is listed" "flush the tank" "$(curl -s "$B/api/due")"
ok "due: its row carries the key"                    "due:2020"       "$(curl -s "$B/api/due")"
no "due: one dated ahead is not"                     "service the boat" "$(curl -s "$B/api/due")"
echo "serve: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
