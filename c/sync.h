/* sync.h -- LAN sync transport endpoints.
 *
 * The merge engine (feed_export / feed_import_from) and the AEAD (ais_crypto) do the
 * work; these glue them: seal an index's merge stream under a one-time token, and
 * unseal + merge a received stream. The socket transport (`ais --export --serve` /
 * `ais --import <url>`) only moves the sealed blob between two LAN devices; it calls
 * these. The crypto module is required; the sockets are BSD on POSIX and Winsock on
 * native Windows (win.h).
 */
#ifndef AIS_SYNC_H
#define AIS_SYNC_H

#include <stddef.h>
#include <stdint.h>
#include "ais.h"

#define AIS_SYNC_PORT 8766       /* default LAN sync port (distinct from --serve's 8765 GUI) */
#define AIS_SYNC_MAX_BLOB (64u * 1024u * 1024u)   /* cap on one sealed transfer, BOTH sides */

/* Assemble A's raw (UNSEALED) bundle -- version byte + blob sections + merge stream --
 * the shared core the file bundle (plaintext) and LAN sync (which seals this) both use.
 * Allocates *OUT (caller frees). Enforces the same size cap as the wire. Returns 0, or -1
 * (incl. when the build lacks the crypto module). */
int sync_export_plain(ais *a, uint8_t **out, size_t *out_len);

/* Parse + merge a raw (UNSEALED) bundle DATA[0..len): version gate, blob-import loop,
 * then merge the record text (last-write-wins). DATA is owned by the caller. Returns 0,
 * -1 (bad args / malformed / I/O, a record that could not be written included: the rest
 * is merged, and the same bundle again completes it), or -2 (unrecognized version byte
 * -- a LOUD failure). */
int sync_import_plain(ais *a, const uint8_t *data, size_t len);

/* Produce A's merge stream (A|/D| lines) sealed under TOKEN, a high-entropy one-time
 * pairing secret. Allocates *OUT (caller frees; wipe with aisc_wipe). Returns 0, or -1
 * (incl. when the build lacks the crypto module). */
int sync_export_sealed(ais *a, const char *token, uint8_t **out, size_t *out_len);

/* Unseal a received SEALED blob (LEN bytes) with TOKEN and merge it into A under
 * last-write-wins. A wrong token or any tampering fails (-1) BEFORE anything is merged,
 * so unauthenticated bytes never reach the store. Returns 0, -1, or -2 (unrecognized
 * version byte, from sync_import_plain). */
int sync_import_sealed(ais *a, const char *token, const uint8_t *sealed, size_t len);

/* HALF a bidirectional exchange succeeded: THIS device merged the peer's records
 * (nothing was lost, the data is here), but the other direction did not complete,
 * so the peer has not got ours. Distinct from -1 because the advice differs: -1
 * means try again, this means try again to finish copying the other way. Only
 * ever returned when BIDIR. */
#define AIS_SYNC_PARTIAL 1

/* Both directions completed, but the two devices are still NOT identical: this
 * round merged a delete that a local edit beat, and the news of that survival
 * (`sts`) was decided after our own stream had already been sent. The peer
 * therefore still has the record deleted, and one more exchange settles it.
 * Positive, like AIS_SYNC_PARTIAL: nothing failed and nothing was lost. */
#define AIS_SYNC_AGAIN 2

/* Serve ONE peer over the LAN: bind PORT, accept a client, check its TOKEN, then send the
 * sealed merge stream and exit (single-shot, ephemeral). TIMEOUT_S bounds the wait. If
 * BIDIR, after sending it also receives and merges the peer's sealed stream (a symmetric
 * full-state exchange -- both converge in one round, no sender/receiver role). 0 on a
 * fully converged exchange, AIS_SYNC_PARTIAL when the peer got our records but we
 * did not get theirs, AIS_SYNC_AGAIN when both converged but a survival decided in
 * this round still has to reach the peer, -2 when PORT is busy, -1 on
 * error/timeout. */
int sync_serve(ais *a, int port, const char *token, int timeout_s, int bidir);

/* Pull from a peer at HOST:PORT: send TOKEN, receive the sealed stream, unseal + merge.
 * If BIDIR, after merging it also seals and sends its own stream back so the peer
 * converges too. TIMEOUT_S bounds I/O. 0 when both converged, AIS_SYNC_PARTIAL when
 * we merged theirs but could not send ours back, -2 on an unrecognized version byte,
 * -1 on error/timeout/auth failure. */
int sync_pull(ais *a, const char *host, int port, const char *token, int timeout_s, int bidir);

/* ----- tag sync: the same exchange over the records under ONE key -----
 * (SYNC_PROTOCOL.md, "Tag sync"; MERGE.md, "A tag sync"). Two-way, and it only
 * adds: no delete, detach or edit is sent or applied, a record crosses with the
 * tag as its only key, and a locked value stays where it is. */

/* What one tag sync moved: records sent, records that arrived as new, and
 * records already here that gained the tag or came back. */
typedef struct { long sent, arrived, tagged; } sync_tag_stats;

/* The token a tag sync runs under: 64 hex digits derived from the pairing TOKEN
 * and key_encode(TAG), the tag fed in 64-byte pieces and then its length
 * (SYNC_PROTOCOL.md). Proof and seal key both follow from it, so a peer that
 * was not told the same tag (a whole-index sync included, in either role)
 * fails the handshake before a record leaves either device. OUT needs 65 bytes.
 * 0, or -1 for a TAG ais_scope_key_ok refuses. */
int sync_tag_token(const char *token, const char *tag, char *out, size_t outsz);

/* How many records a tag sync would send from A, and how many locked ones it
 * would hold back. Writes nothing. 0, or -1. */
int sync_tag_count(ais *a, const char *tag, long *records, long *locked);

/* The tag payload unsealed: the version byte, the B| bodies, the record lines
 * (what sync_serve_tag seals). sync_export_plain_tag allocates *OUT (caller
 * frees). sync_import_plain_tag merges one: 0, -1 on a malformed payload or
 * one carrying more than 4096 bodies (refused whole, nothing written) and when
 * a record could not be written, -2 on an unknown version byte. */
int sync_export_plain_tag(ais *a, const char *tag, uint8_t **out, size_t *out_len, long *records);
int sync_import_plain_tag(ais *a, const char *tag, const uint8_t *data, size_t len,
                          long *created, long *tagged);

/* sync_serve and sync_pull for one tag, always two-way. The joiner builds what
 * it sends before it merges what it received. Return values as sync_serve and
 * sync_pull; ST (may be NULL) gets the counts. A tag host gives up after
 * sixteen wrong proofs (-1). */
int sync_serve_tag(ais *a, int port, const char *token, const char *tag, int timeout_s,
                   sync_tag_stats *st);
int sync_pull_tag(ais *a, const char *host, int port, const char *token, const char *tag,
                  int timeout_s, sync_tag_stats *st);

/* The CLI forms, `ais --sync --serve --just TAG` and `ais --sync URL --token T
 * --just TAG`: as sync_serve_lan and sync_pull_url with BIDIR, for one tag. They
 * print what moved and do not mark the index as synced with a peer. */
int sync_serve_lan_tag(ais *a, int port, int timeout_s, const char *tag);
int sync_pull_url_tag(ais *a, const char *url, const char *token, int timeout_s,
                      const char *tag);

/* High-level CLI wrappers (these also generate the token and print the pairing line). */

/* Generate a one-time token, print the pairing line (URL + token) for the peer, then serve
 * ONE pull over the LAN on PORT for up to TIMEOUT_S. If BIDIR, the exchange is symmetric
 * (both converge) and the printed pairing line is `ais --sync` rather than `ais --import`.
 * 0 on a served peer, 1 for AIS_SYNC_PARTIAL, 2 for AIS_SYNC_AGAIN, -1 otherwise. */
int sync_serve_lan(ais *a, int port, int timeout_s, int bidir);

/* Parse URL (`http://host:port` or `host:port`; default port AIS_SYNC_PORT) and pull from
 * it with TOKEN, merging into A. If BIDIR, also sends A's stream back so the peer converges.
 * 0 on success, 1 for AIS_SYNC_PARTIAL, -1 otherwise. */
int sync_pull_url(ais *a, const char *url, const char *token, int timeout_s, int bidir);

/* ----- folder auto-sync: a framed per-device bundle in a shared folder (Syncthing /
 * cloud folder). The merge is conflict-free; these add the file-level protocol. ----- */

/* Load (or generate+persist on first use) this device's sync identity from
 * <index>/syncid. ID_HEX must hold >= 17 bytes (16 hex + NUL); NONCE is 16 bytes.
 * 0 on success, -1 on error. sync_device_new forces a FRESH identity (clone heal). */
int sync_device_id(ais *a, char *id_hex, size_t idsz, uint8_t nonce[16]);
int sync_device_new(ais *a, char *id_hex, size_t idsz, uint8_t nonce[16]);

/* Wrap sync_export_plain in a self-describing FILE frame (magic+ver+nonce+seq+len+crc32)
 * so a torn/partial/corrupt read is rejected wholesale. Allocates *OUT (caller frees). */
int sync_export_framed(ais *a, const uint8_t nonce[16], uint64_t seq,
                       uint8_t **out, size_t *out_len);

/* The first byte of a plain bundle: the container version. A file WITHOUT it is
 * a bare merge stream (what `ais --export` and `--dump` write) and is accepted
 * too -- see sync_import_plain. */
#define AIS_SYNC_PROTO 1

/* Verify a framed bundle and merge it. -1 = short/truncated/corrupt (REJECTED before
 * any merge), -2 = unknown frame version, 0 = merged. NONCE_OUT / SEQ_OUT (optional)
 * get the writer's nonce and write-sequence. DATA owned by caller. */
int sync_import_framed(ais *a, const uint8_t *data, size_t len,
                       uint8_t nonce_out[16], uint64_t *seq_out);

/* One folder-sync pass: import every well-formed peer <id>.aisb in FOLDER, then write
 * our own atomically; heals a device-id clone (nonce mismatch).
 *
 * The folder is never CREATED, and a folder synced with before is refused once it
 * holds no device bundle at all: sync IS the backup here, and a pass that reports
 * success while writing into a typo, an unmounted drive, or an emptied share is
 * the one failure the user cannot detect until the data is needed.
 *
 *   0                       synced
 *   AIS_FOLDER_MISSING      no such folder (or a dangling symlink)
 *   AIS_FOLDER_NOTDIR       the path exists but is not a directory
 *   AIS_FOLDER_STAT         it could not be examined; errno says why
 *   AIS_FOLDER_STRANGER     we synced here before and it now holds no device
 *                           bundle at all: an unmounted drive, or an emptied share
 *   AIS_FOLDER_NOWRITE      imports may have applied, but our bundle could not be written
 *   AIS_FOLDER_PEERNEW      bundles are here, all from a NEWER ais: nothing could be read
 *   AIS_FOLDER_UNREADABLE   bundles are here, none readable (partial or damaged)
 *   -1                      any other failure
 *
 * FORCE (the -y path) accepts an empty remembered folder and re-establishes it; it
 * does not create anything and does not bypass the other checks.
 *
 * Known limit: a folder is identified by its PATH, never by the filesystem behind
 * it, so the first pass into an unmounted mount point succeeds and writes into the
 * underlying directory. */
#define AIS_FOLDER_MISSING   (-2)
#define AIS_FOLDER_NOTDIR    (-3)
#define AIS_FOLDER_STAT      (-4)
#define AIS_FOLDER_STRANGER  (-5)
#define AIS_FOLDER_NOWRITE   (-6)
#define AIS_FOLDER_PEERNEW   (-7)
#define AIS_FOLDER_UNREADABLE (-8)

int sync_folder_once(ais *a, const char *folder);
int sync_folder_once_force(ais *a, const char *folder, int force);

/* Parse a sync URL into HOST (bounded by HOSTSZ) and *PORT: "http(s)://host[:port][/path]"
 * or "host[:port]"; a missing port defaults to AIS_SYNC_PORT. Pure string logic (no
 * sockets/crypto), always compiled. 0 on success, -1 if the host is empty or the port
 * is outside 1..65535. */
int sync_parse_url(const char *url, char *host, size_t hostsz, int *port);

/* Does URL name a host on a private network? The front ends ask before a join,
 * because a sync link can arrive from anywhere and a join sends the whole index
 * to the host it names. 1 for a dotted quad in 10/8, 172.16/12, 192.168/16,
 * 127/8, 169.254/16 or 100.64/10 (carrier NAT, which VPN meshes use), for
 * "localhost", for a single-label name that starts with a letter (a router's
 * DHCP name, /etc/hosts) and for a name under .local, .lan or .home.arpa. 0 for
 * every other host, which includes each numeric form the resolver reads
 * differently from a dotted quad (one number, hex, a leading zero), a rooted
 * single label ("ai.") and any name holding a byte other than a letter, a
 * digit, '.', '-' or '_'. -1 when
 * sync_parse_url refuses URL. Pure string logic: it resolves nothing, so a
 * local-looking name that a hostile resolver points elsewhere still answers 1. */
int sync_url_is_local(const char *url);

#endif /* AIS_SYNC_H */
