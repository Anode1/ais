# AIS LAN sync, protocol spec (IMPLEMENTED)

## Goal
One-shot, no-cloud, no-dependency transfer of an index between two devices on the same
network, then reconcile via the merge-aware `--import` (see `doc/dev/MERGE.md`). Reuses the
`--serve` socket pattern. This is the "push my phone to my laptop right now, nothing
installed, same Wi-Fi" path; for set-and-forget or cross-network sync, use Syncthing
(see `doc/SYNC.md`).

## Status (as built)
Decisions LOCKED: full tombstone-union merge (decision B), end-to-end encrypted from the
start, CLI = `--export` / `--import <url>` (no `--remote`), `--import` merge-aware for all
sources, plain `--dump` unchanged. **Built, wired, and tested** (unit tests incl. a
forked-loopback socket test): `ais --export --serve [PORT]` serves one peer (prints token +
URL); `ais --import <url> --token T` pulls and merges. Blob transfer is done (below); remaining follow-ups: GUI polish.

    device A                                            device B
      store ──feed_export──► B|blobs/x|len     (a document body, then raw bytes; first)
                             E|ts|hash|value   (in-place edits)
                             C|ts|hash         (the next A|'s TRUE time, when raised)
                             A|ts|keys|value  (live records)
                             M|ts|hash|value   (an extra link, at its store position)
                             D|ts|hash         (record tombstones)
                             K|ts|hash|key     (key-detaches)
                             T|ts|hash|key     (key-ATTACHES; K|'s mirror)
                             Y|ts|=|tag|group|n|  (synonyms; also Y|ts|-|tag|group|n|, Y|ts|~|group|group|)
                             │
                       aisc_seal_key(k_seal)    k_seal = subkey(token,"seal");
                             │                  the token itself is NEVER sent
                       sync_serve ──challenge─► sync_pull
                             ◄────── proof ──── (answer = keyed proof of
                       (verify; [len][sealed])   token+challenge)
                                                      │
                                               aisc_unseal_key(k_seal) ◄─ wrong token / tampering
                                                      │                   rejected HERE, before
                                               feed_import_from_map ┐     anything is merged
                                                                  ▼
                                                          store (merge): live records arrive,
                                                          deletions propagate, last-write-wins by ts

1. **Engine: tombstone-union merge** (`doc/dev/MERGE.md`): **DONE**. `--import` is merge-aware;
   timestamped content-addressed tombstones; last-write-wins; BOTH record-level (`tomb`) and
   key-level (`ktomb`): a key-detach travels as a `K|<ts>|<hash>|<key>` line (`ais_merge_detach`)
   and stays removed after sync.
2. **Transport: `sync.c`**: **DONE**. `sync_export_sealed`/`sync_import_sealed` (seal / merge a
   stream), `sync_serve`/`sync_pull` (ephemeral single-client TCP, token auth, timeouts),
   `aisc_seal_key`/`aisc_unseal_key`/`aisc_subkey`/`aisc_token` (crypto). Forked-loopback test green.
3. **CLI surface**: **DONE**. `ais --export --serve [PORT]` (`sync_serve_lan`: token + pairing
   line, then `sync_serve`) and `ais --import <url> --token T` (`sync_pull_url`: parse host:port,
   `sync_pull`); `--token` flag added; `ais --export` to stdout unchanged.
4. **GUI: a "Sync" surface**: **DONE**. Host / Join on the phone (Android, and iOS in
   TestFlight) and in the desktop web GUI, each host showing a QR.

Owner: the sync/engine track. All decisions locked; `ktomb` key-detach shipped (merges via the `K|` line).

## Non-goals (this is where the weight lives, kept out on purpose)
- No auto-discovery (no mDNS/multicast). Pairing is manual: IP:port + token, shown as text and a QR.
- No cross-internet, relays, or NAT traversal. Same LAN only.
- No continuous/background sync. One run, one transfer, the server exits.
- No TLS/cert machinery. Security is a one-time token plus an ephemeral, single-use server (below).

## What moves
Only the real, non-rebuildable data:

    store      append-only records
    tomb       deletions
    edits      in-place value edits (E|)
    ktomb      key-detaches (K|)
    katt       key-attaches (T|)
    synonyms   tags a search reads as one (Y|)
    blobs/     documents saved by `doc` (only the bodies a live record points at)

`sts` reaches the stream only as a raised `A|` time with its `C|`. NOT `idx/`, `off`,
`multi`, `next_id`, `version`, `lock`, `mts`, `syncid`, `synced`, `foldsync` (rebuilt or
local-only).

The **full store** is sent: device id spaces are independent, so an id-delta
("records after id N") is meaningless across devices. `put`/`merge` are idempotent and
dedup by content, so re-sending the whole store is safe and only genuinely-new records
land. Stores are small plain text; optimize to a ts/hash delta later only if size warrants.

## CLI
Reuses the existing dump/import vocabulary. The only new verb is `--export`; there is no
`--remote` flag (a URL operand is self-evidently remote, otherwise it is stdin/file).

    ais --export --serve [PORT]
        Serve to ONE authenticated peer over the LAN. Print the command the other device
        runs (URL and a one-time high-entropy TOKEN; the QR is drawn by the web page and the
        app, not the CLI). Exit on the first successful import, or after 120 s. (Bare `ais --export`, without `--serve`, writes the A|/D| merge stream
        to stdout; `--dump` prints plain records, local.)

    ais --import <url> --token TOK
        Remote: fetch the peer's export stream, decrypt with TOKEN, and MERGE into the
        current index (last-write-wins; deletions included). Print
        `sync: merged from HOST:PORT` (`--sync`: `sync: converged with HOST:PORT`).

    ais --import < file
        Local: stdin, unchanged surface, same merge path as the remote case.

    ais --sync --serve [PORT] --just TAG
    ais --sync <url> --token TOK --just TAG
        The two-way exchange for the records under TAG only (see "Tag sync").
        Prints `sync: tag TAG: N sent, M arrived, K already here gained the tag.`

`--import` is merge-aware for both sources (stdin / URL); any operand is a peer address,
`host[:port]` with or without `http(s)://` (`sync_parse_url`), never a file name. The only remote-only flag is `--token`
(auth only). Phone GUI: scan the QR to fill url+token, one tap to import.

## Wire protocol (a raw length-framed exchange)
The client is `ais` itself (no browser involved), so the protocol is a small raw exchange. The token
is NEVER sent; the client proves knowledge by answering a fresh challenge:

    server -> client:   challenge   (24 random bytes, fresh per session)
    client -> server:   proof       (32 bytes = BLAKE2b-keyed(token, "ais-sync-auth-v1" || challenge))
    server verifies the proof in constant time; on a mismatch it serves nothing, closes that
      connection (no error body, so it does not reveal whether data exists), warns once on
      stderr and keeps waiting for another attempt until the deadline.
    server -> client:   [4-byte big-endian length][sealed blob]
       sealed = aisc_seal_key(k_seal, the sealed payload below), k_seal = BLAKE2b-keyed(token,
       "ais-sync-seal-v1"), a DIFFERENT subkey than the proof.
    client reads length + blob, aisc_unseal_key(k_seal, ...), then feed_import_from_map.

The token never crosses the wire and the seal key is a domain-separated subkey, so a passive
sniffer who captures the whole handshake learns neither the token nor `k_seal` and cannot
decrypt the stream. The sealed blob is `version(1) | nonce(24) | ciphertext | tag(16)` (the
version byte authenticated as AD, for algorithm agility). The whole merge stream (records +
tombstones, incl. any `aisc:` markers) is one blob, capped at 64 MiB (`AIS_SYNC_MAX_BLOB`) on
both ends: the sender caps the plaintext, the receiver the sealed length, which is 41 bytes
longer, so a plaintext within 41 bytes of the cap is sent and then refused. Both sides
set `SO_RCVTIMEO`/`SO_SNDTIMEO` so a stalled peer cannot hang it; the server is single-client
and exits after one pull.

## Sealed payload format (records + blob files)
Inside the sealed blob, the *plaintext* is versioned and self-describing:

    byte 0        AIS_SYNC_PROTO (=1), the payload-format version. This is distinct from the
                  AEAD-frame version byte above (line ~103): that one guards the crypto
                  envelope, this one guards the plaintext layout. Any other byte below 0x20,
                  or an `AISB` folder-bundle header, makes the importer merge NOTHING and
                  return loud (-2), reported as "the other device runs a different AIS
                  version -- update both", so a format skew can never silently half-apply.
                  A printable first byte is a bare merge stream (or a `--dump`) with no
                  version byte.
    blob section  zero or more  B|blobs/<name>|<size>\n  headers, each followed by <size> raw
                  bytes: the doc blob FILES themselves. The section ends at the first line
                  that does not start with "B|".
    record stream the feed_export text (E|, C|, A|, M|, D|, K|, T|, Y|; the verbs below), from there to end of
                  payload, unchanged from the one-way format, so this byte-0 gate is the
                  only thing an older peer would trip on.

Blob merge is by NAME + CONTENT (blobs are immutable and timestamp-named, so never by mtime):
same name + identical bytes = skip (dedup); same name + different bytes = keep BOTH (the
incoming file lands as `blobs/<stem>~<16-hex FNV-1a of the body><ext>`, with `-N` added only
on a hash collision; `ais_doc_blob_place`) and the incoming record's value is repointed,
covering both the plain `blobs/X` and the encrypted `aisc:@blobs/X` value forms. The relpath is
validated to stay inside `blobs/` (`ais_blob_rel_ok`: one name after `blobs/`). The export skips a
document once the running total of blob bytes passes `AIS_SYNC_MAX_BLOB` (64 MiB) and continues;
the import checks only that each blob fits inside the payload; plain `--export` has no cap.

## Two-way in one round (`--sync`, bidir)
`sync_serve`/`sync_pull` take a `bidir` flag; with it set, one connection carries the sealed
payload BOTH ways (server sends then receives+merges, client the reverse), so both devices
converge in a single round with no fixed sender/receiver, safe because the merge is a CRDT
(`MERGE.md`). CLI verb `ais --sync --serve [PORT]` / `ais --sync <url> --token T`; the mobile
app's one "Sync" button (Host / Join) runs the same exchange. One-way `--export`/`--import`
(`bidir=0`) stays for a deliberate one-directional copy.

## Merge / convergence
Reconcile is the content-keyed, ts-resolved tombstone-union merge (see `MERGE.md`).
`--export` (`feed_export_capped`) emits, in this order: document bodies
(`B|blobs/<name>|<len>` plus that many raw bytes), first because a record may point at one
and `sync_import_plain` reads the blob section before the records; in-place edits
(`E|ts|hash|value`); adds (`A|ts|keys|value`), each optionally preceded by a
`C|ts|hash` carrying its TRUE time when the exported one was raised to beat a peer's
tombstone, and `M|ts|hash|value` for every extra link on a multi-value record (emitted where
the extra line sits in the store, which may be after other records' `A|`);
record tombstones (`D|ts|hash`); per-key detaches (`K|ts|hash|key`); and per-key ATTACHES (`T|ts|hash|key`),
which say when a key went onto a record that already existed: without them a key any
device had once detached could never be re-attached anywhere in the mesh; synonyms last
(`Y|ts|=|tag|group|n|`, `Y|ts|-|tag|group|n|` for a tag that left it, and
`Y|ts|~|group|group|` for two groups that are one).

The `E|` lines precede the adds so a peer edits its record before the `A|` for the new
value can create a second one (`MERGE.md`).

`--import` replays them through `feed_import_from`, where `put` is idempotent (dedup by
content), a run of `A|` lines resolves its values in one pass, `ais_merge_edit` applies
an edit in place, `ais_merge_del_many` unions the record tombstones a batch at a time,
`ais_merge_detach` unions the key-detaches (so a removed tag stays removed after sync),
and `ais_merge_attach_many` applies the attaches, likewise batched. `D|` and `T|` are
buffered because resolving one means scanning the store for the value it names, and a scan
per line made an import cost O(lines x records); the buffers preserve stream order.

An older AIS skips a verb it does not know, loudly, and imports the rest intact
(`MERGE.md` has the release rule that follows). `C|` and `T|` are sanctioned from
0.3.15 on that rule, `E|` from 0.3.21.
Additions and deletions both converge,
last-write-wins by time: a record's effective time is `max(ts, mts, sts)` against a `D|`,
`max(ts, katt)` against a `K|` (delete-after-add wins; re-add-after-delete wins), deterministic for one user across their own devices. One-way by nature: after A
imports B, A holds A+B and B is unchanged; full convergence is both sides importing from
the other.

## Security model (end-to-end encrypted, from the start)
The local web `--serve` binds 127.0.0.1 deliberately; `--export --serve` (and `--sync
--serve`) bind all interfaces so a LAN peer can reach them, and the channel is encrypted
end-to-end:
- the exporting device generates a **high-entropy one-time token** (>= 128-bit random,
  shown as text and a QR, never a short human PIN);
- the token is the shared secret but **never travels**: the client proves knowledge by
  answering a fresh challenge with `BLAKE2b-keyed(token, "...-auth-v1" || challenge)`, so a
  sniffer who sees the proof cannot recover the token or replay it on a later session;
- the body is sealed with **XChaCha20-Poly1305** under a SEPARATE subkey
  `BLAKE2b-keyed(token, "...-seal-v1")`, domain-separated from the auth proof, so observing
  the handshake never yields the seal key; a MITM sees only ciphertext and tampering fails
  the Poly1305 tag (and a version byte allows future algorithm changes);
- **ephemeral + single client**: the server runs only during the export, serves one
  authenticated peer, and exits on first success or after 120 s.

Cost is negligible. Because the token is already high-entropy random, we do NOT use the
memory-hard Argon2id (that exists to slow brute-force of weak passphrases). A fast KDF
over the token (Monocypher `crypto_blake2b_keyed`, HKDF-style) yields the session key in
microseconds, and XChaCha20-Poly1305 runs at GB/s, so a personal store encrypts
instantly. No Argon2 cost, no PAKE, no TLS/cert machinery.

Why a long token and not a short code: a short human code would need a PAKE (SPAKE2, as
in Magic Wormhole) to resist offline guessing. We sidestep that by showing a long token
via QR/paste, so direct key derivation is safe and simple.

Covered: a passive snoop AND an active MITM on a hostile LAN get only ciphertext without
the token, which is infeasible to brute-force. Still out of scope: cross-internet reach
(no relay), which remains Syncthing's job.

The token authenticates the two ends to each other and says nothing about who the
host is: a link (`ais://sync?host=...&token=...`) can arrive in a message, and a
join sends the whole index to the host it names. So the front ends ask before
joining a host outside the private networks: `sync_url_is_local` (sync.h) answers
0 for it, the app shows "Not on your network" with Cancel as the default, and
`POST /api/sync/join` answers `not local` until the page resends with `?far=1`.
The check reads the address as text and resolves nothing. The CLI does not ask:
its address is typed by the person running it.

## Tag sync

`--sync` for the records under one key: `ais --sync --serve --just TAG` on the
host, `ais --sync <url> --token T --just TAG` on the joiner, and "Sync one tag"
in the apps. Always two-way. What the stream holds and how it merges is in
`MERGE.md`, "A tag sync"; this is the transport.

- **The token both sides run under is derived from the tag** (`sync_tag_token`):
  `k = subkey(token, "ais-sync-tag-v1")`, then for each 64 bytes of
  `key_encode(TAG)` `k = subkey(k, "ais-sync-tag-part", piece)`, then
  `k = subkey(k, "ais-sync-tag-len", length)`, in hex. In pieces because
  `aisc_subkey` reads 128 bytes of label and context: fed whole, two tags
  sharing their first 113 bytes derived one token. The proof and the seal key both follow from it. A peer that
  was not told the same tag cannot complete the handshake: a whole-index joiner
  against a tag host, a tag joiner against a whole-index host, a joiner naming
  another tag, and every ais released before the feature all stop at the proof,
  with only the challenge on the wire. This matters because each side sends its
  stream unconditionally once the proof passes; a flag in the payload would
  arrive after the whole index had left.
- The wire, the container (version byte, `B|` section, record lines) and the
  seal are those of `--sync`.
- **The joiner builds what it sends before it merges what it received.** The
  count the user agreed to stays true, and a host cannot file a value it guessed
  under the tag on the joiner and get that record sent back.
- A document body is placed when a line names it and removed again unless a
  live record holds that value once the line is merged, so a peer cannot leave
  unreferenced files behind. A payload may carry at most 4096 bodies and is
  refused whole beyond that.
- **A tag host stops after sixteen wrong proofs.** The whole-index host retries
  for free because its only secret is 128 random bits. A tag host has a second
  one, the tag, which is a word, and a wrong proof may be a guess at it by
  someone who holds the token. It may equally be any device on the network
  sending 32 bytes, so the limit is a trade: sixteen stops a dictionary, and
  spending a code this way costs sixteen connections. A connection that sends
  no full proof does not count.
- The CLI prints how many items go before it connects, on both commands, and
  the join command it prints quotes the tag for a shell.
- A tag sync does not mark the index as synced with a peer (`sync_mark_peered`):
  it is no backup of anything.

`tests/tagsync.sh` runs the mismatches against the previous release, built from
its tag, in both roles.

## Implementation notes (as built)
- New file `sync.c` (+ `sync.h`), gated on the crypto module; a build without it gets inert
  stubs that return -1. BSD sockets on POSIX, Winsock on native Windows through `win.h`. It does NOT reuse `serve.c` (that loop is HTTP-on-127.0.0.1 for the
  browser GUI); `sync.c` has its own small raw socket code that binds the LAN.
- Token from `aisc_token` (OS RNG via `ais_crypto`'s `rand_bytes`).
- The seal derives the key as a keyed subkey, `aisc_subkey(token, "ais-sync-seal-v1")`, and
  uses XChaCha20-Poly1305 (`aisc_seal_key` / `aisc_unseal_key`), no Argon2.
- Tested by `test_sync_sealed` (sealed-stream round-trip) and `test_sync_socket` (a forked
  client/server over loopback) in `c/tests.c`.

## Remaining work & follow-ups
1. **Blob files**: **DONE** (see "Sealed payload format" above). The doc blob FILES now travel
   in the sealed payload ahead of the record stream, with keep-both-on-collision and value
   repointing, so a synced doc reference no longer dangles.
2. **QR / scan-to-join**: pairing link defined: `ais://sync?host=<ip:port>&token=<hex>`. The
   phone registers the `ais://` scheme (Android intent-filter + iOS `CFBundleURLTypes`) and a
   thin native `MethodChannel` (`ais/deeplink`, MainActivity / SceneDelegate) hands a scanned
   link to Dart, which CONFIRMS then joins, so the phone's OWN camera scans (no bundled QR
   scanner / no ML Kit). **DONE**: a host renders the link as a QR, the desktop web Sync page
   with `qrGen` in `serve.c` and the phone with the pure-Dart `qr_flutter`. An iPhone in
   TestFlight synced with an Android phone on 2026-10-09. The link is confirmed before any
   sync because it can arrive from anywhere.
3. `--export` bind on multi-homed machines: all interfaces (current), or prompt which one?
4. Full-store merge is an O(store) scan per sync: fine at personal scale.

Resolved during implementation: the merge IS built (was "does --merge union tombstones?");
the as-built refinements to identity, hash and migration are in `MERGE.md`'s header.
