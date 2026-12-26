/* embed.h -- in-process API for EMBEDDERS (Flutter dart:ffi, a native mobile
 * plugin, any host that links the engine instead of shelling out to the CLI).
 *
 * The same engine as the CLI and `ais --serve`: recall returns the exact
 * "id|value\n" text the web /api/get returns, so every front-end shares one
 * contract. Handles are void*: an opaque pointer (Dart Pointer<Void>), no struct
 * layout to track across the FFI boundary.
 *
 *   void *h = ais_embed_open("/path/to/index");   // NULL on failure
 *   char *r = ais_embed_recall(h, "venice italy", 0);  // 0 = AND, 1 = OR
 *   ...                                            // r is "id|value\n"...
 *   ais_embed_free(r);
 *   ais_embed_store(h, "venice italy", "https://example.org/p");
 *   ais_embed_close(h);
 */
/* The rules a signature cannot state, and every embedder needs:
 *
 * - NOTHING HERE BELONGS ON THE UI THREAD. ais_embed_sync_serve blocks for up to
 *   its timeout (300 s) waiting for a peer, and ais_embed_sync_pull blocks for
 *   the transfer. The Flutter app runs them on a background isolate.
 * - ONE HANDLE PER THREAD. The write lock belongs to the open file, so two
 *   threads on one handle both hold it and their records get the same ids. A
 *   background call opens its own handle on the same directory and closes it
 *   when done; the Flutter app does so for each one (_offThread, ais_ffi.dart).
 * - ONE SYNC AT A TIME. A scanned pairing link can arrive while a sync is
 *   already running; the Flutter app keeps a _syncBusy flag and refuses the
 *   second.
 * - ais_embed_open takes no lock; each write takes a blocking exclusive lock on
 *   the index for its own duration, so a write waits for one in another thread.
 * - SIGPIPE from a dropped socket is ignored inside this layer, so a peer
 *   hanging up mid-sync does not terminate the host process. There is no fork()
 *   on this path (that lives only in the CLI and the web host), which is what
 *   makes it usable on iOS.
 */
#ifndef AIS_EMBED_H
#define AIS_EMBED_H

#include <stddef.h>     /* size_t */

/* Open (creating if absent) the index directory. Takes no lock (each write locks
 * for itself). Returns an opaque handle, or NULL on failure. */
void *ais_embed_open(const char *dir);

/* Recall records under space-separated KEYS. or_mode is the mode switch:
 * 0 = AND (intersection), non-zero = OR (union); no automatic relaxation. A key
 * stands for its synonyms too (ais_search), here, in the page call below and in
 * ais_embed_timeline_key. Returns a newly allocated, NUL-terminated buffer of
 * "id|value\n" lines (empty string if no matches); free with ais_embed_free().
 * NULL on bad args / OOM. */
char *ais_embed_recall(void *handle, const char *keys, int or_mode);

/* Keyset page of ais_embed_recall, for scrolling a large match set: emit the
 * COUNT records with id > AFTER (AFTER <= 0 from the first, COUNT <= 0 = whole
 * set). Ids ascend, so the host reads the largest id in the page and passes it
 * back as AFTER for the next page. Same "id|value\n" format; free with
 * ais_embed_free(). NULL on bad args / OOM. */
char *ais_embed_recall_page(void *handle, const char *keys, int or_mode,
                            long after, int count);

/* Content search: recall records whose VALUE contains NEEDLE (a plain substring,
 * case ignored). Same "id|value\n" line format as ais_embed_recall.
 * Returns a newly allocated, NUL-terminated buffer (empty string if nothing
 * matches); free with ais_embed_free(). NULL on bad args / OOM. */
char *ais_embed_find(void *handle, const char *needle);

/* Store VALUE under KEYS. Returns the record id (> 0), -1 on error, or -4 when
 * the record is in the store but its offset or postings are not (see ais_put). */
long  ais_embed_store(void *handle, const char *keys, const char *value);

/* Store VALUE under KEYS, ENCRYPTED under PASSPHRASE (the "aisc:" marker), for a
 * GUI's "encrypt" toggle. Returns the record id (> 0), -1 (error, or the
 * crypto module is not built), or -4 as ais_embed_store. PASSPHRASE is used,
 * not retained. */
long  ais_embed_store_encrypted(void *handle, const char *keys,
                                const char *value, const char *passphrase);

/* Decrypt a marked ("aisc:") inline VALUE under PASSPHRASE, returning the
 * cleartext as a freshly-allocated string (free with ais_embed_free), or NULL
 * (wrong passphrase, not an inline secret, or crypto not built). Encrypted
 * DOCUMENTS (aisc:@blob) are revealed via the CLI, not here. */
char *ais_embed_reveal(const char *marked_value, const char *passphrase);

/* Delete record ID (the id is the "id|value" handle from recall/timeline).
 * Returns 0 on success, -1 on error. */
int   ais_embed_del(void *handle, long id);

/* Remove TAG from every record filed under it and keep the records: the
 * engine's ais_untag_key, the app's "Remove tag". Returns how many records lost
 * the tag (0 for a tag none carries), or -1 on error or an empty TAG. The cost
 * is quadratic in the records under TAG (about 2 s for 5,000), so the app
 * calls it off the UI isolate unless the caller cannot wait. */
int   ais_embed_untag(void *handle, const char *tag);

/* Rename TAG to TO on every record under it: the engine's ais_rename_key, the
 * app's "Rename tag". Returns how many records were renamed, or -1 on error or
 * a TO that is not one key. Same cost as ais_embed_untag. */
int   ais_embed_rename_tag(void *handle, const char *tag, const char *to);

/* Synonyms, tags that a search reads as one: each group as a line of its tags,
 * alphabetical, a space between. Free with ais_embed_free(). */
char *ais_embed_synonyms(void *handle);

/* Make TAG and OTHER synonyms; take TAG out of its group. ais_synonym_add's and
 * ais_synonym_del's codes: done from 0 up; -1 on error; -2 when the group is full;
 * -3 for a name that is not one tag. */
int   ais_embed_synonym_add(void *handle, const char *tag, const char *other);
int   ais_embed_synonym_del(void *handle, const char *tag);

/* Edit record ID's keys: each bare token in KEYS attaches, each "-key" detaches.
 * The id and value are unchanged. Returns 0, or -1 if id is unknown/deleted. */
int   ais_embed_update(void *handle, long id, const char *keys);

/* Replace record ID's VALUE (OLD_VALUE -> NEW_VALUE), preserving its id, ts and
 * keys. OLD_VALUE must be the record's exact stored value (the "id|value" handle
 * from recall/timeline). Returns 0, or -1 if the id is unknown, the value does
 * not match (nothing is changed), or on IO error; -2/-3 when a live/deleted
 * record already holds NEW_VALUE (see ais_set_value). */
int   ais_embed_set_value(void *handle, long id, const char *old_value,
                          const char *new_value);

/* Doc-aware ais_embed_set_value: TEXT may span lines, and the representation is
 * chosen at this write as saving does (multi-line to a fresh blob, one line
 * inline). OLD_VALUE is the stored string; for a document that is its "blobs/"
 * path. On success NEWVAL (when non-NULL, NVSZ bytes) gets the value the
 * record now stores -- the trimmed line or the fresh blob's path. Same return
 * codes. */
int   ais_embed_set_value_text(void *handle, long id, const char *old_value,
                               const char *text, char *newval, int nvsz);

/* ais_embed_set_value_text for a locked ("aisc:") OLD_VALUE: TEXT is sealed under
 * PASSPHRASE, which must open OLD_VALUE (-5 when it does not). Two key
 * derivations, so off the UI isolate. See ais_set_value_locked. */
int   ais_embed_set_value_locked(void *handle, long id, const char *old_value,
                                 const char *text, const char *passphrase,
                                 char *newval, int nvsz);

/* The WHOLE document behind a "blobs/" VALUE, for an editor to start from
 * (ais_embed_display is a bounded preview and may cut the tail). Freshly
 * allocated, free with ais_embed_free(). NULL when VALUE is not a document
 * blob present on this device, is not editable as text (NUL / non-UTF-8, see
 * ais_doc_text_ok), or exceeds AIS_EMBED_DOC_EDIT_MAX. */
char *ais_embed_doc_read(void *handle, const char *value);

/* The largest document ais_embed_doc_read hands to an editor: bigger bodies
 * stay view-only (three in-memory copies ride every edit on a phone). */
#define AIS_EMBED_DOC_EDIT_MAX (1024 * 1024)

/* Sync (Receive): pull + merge a peer's `ais --export --serve` over the LAN,
 * last-writer-wins by timestamp. URL is http://host[:port]; TOKEN is the peer's
 * one-time token. Returns 0 (merged), -1 (bad args / malformed URL), or -2
 * (could not connect, wrong token, or timeout). Does not print. */
int   ais_embed_pull(void *handle, const char *url, const char *token);

/* Sync (Send): serve this index to ONE LAN peer that pulls with
 * `ais --import <url> --token TOKEN`. Single-shot: blocks up to an internal
 * timeout waiting for one peer, then returns (run it off the host's UI thread).
 * TOKEN is a shared secret the caller shows the user; the peer must supply the
 * same. Returns 0 (a peer pulled and merged), -1 (bad args), -2 (no peer
 * completed: timeout, wrong token, or error), or -3 (the port is busy: bind
 * failed, returned at once, not after the timeout). Does not print. */
int   ais_embed_serve(void *handle, int port, const char *token);

/* The direction-less "Sync": like pull/serve, but a SYMMETRIC exchange -- after
 * the one-way transfer each side also sends the other way, so BOTH converge in
 * one round (no sender/receiver role). One device hosts (sync_serve), the other
 * joins (sync_pull); either way both end up merged.
 *
 * Same return codes, plus two POSITIVE ones. Neither is a failure: nothing was
 * lost, and running the sync again finishes the job.
 *   1 = HALF DONE -- one direction completed and the other did not, so records
 *       crossed but the two devices are not identical yet.
 *   2 = RUN IT AGAIN -- both directions completed, but a record here outlived a
 *       delete that arrived in this same round, decided after our own stream had
 *       gone out. The peer still has the record deleted; one more exchange
 *       settles it. Only ais_embed_sync_serve returns it: the joiner sends
 *       last, so its stream already carries the news. */
int   ais_embed_sync_pull(void *handle, const char *url, const char *token);
/* sync_url_is_local (sync.h) for the app: 1 when URL names a host on a private
 * network, 0 when it does not, -1 when URL does not parse. Takes no handle. */
int   ais_embed_url_is_local(const char *url);
int   ais_embed_sync_serve(void *handle, int port, const char *token);

/* ---- tag sync: the same exchange for the records under ONE tag ----------
 * (sync.h, "tag sync"). Two-way and it only adds; a peer not told the same tag
 * fails the handshake. Results come back as text so no integer width crosses
 * the seam: free each with ais_embed_free. */

/* "<records> <locked>": how many records a sync of TAG would send from here and
 * how many locked ones it would hold back. NULL on a NULL handle or a TAG no
 * tag sync takes (ais_scope_key_ok): blank, comma, leading '-', a due: tag. */
char *ais_embed_tag_count(void *handle, const char *tag);

/* Host or join one tag sync. Blocking, like ais_embed_sync_serve and
 * ais_embed_sync_pull, and with their return codes, here as the first field of
 * "<code> <sent> <arrived> <tagged>": records sent, records that arrived as
 * new, and records already here that gained the tag or came back. NULL only
 * when out of memory. */
char *ais_embed_sync_serve_tag(void *handle, int port, const char *token, const char *tag);
char *ais_embed_sync_pull_tag(void *handle, const char *url, const char *token,
                              const char *tag);

/* File bundle (offline sync): write the WHOLE index to PATH as a PLAINTEXT bundle
 * (no passphrase, no AEAD), to move by any channel (Drive / USB / email) and import
 * elsewhere -- covering PC<->PC and Windows, which live LAN sync can't. Encrypted
 * VALUES stay opaque (already "aisc:" ciphertext in the store, carried as-is).
 * File I/O only, no sockets. Returns 0, or -1 (bad args / write). */
int   ais_embed_export_bundle(void *handle, const char *path);

/* Read the plaintext bundle at PATH (capped at AIS_SYNC_MAX_BLOB) and merge it into
 * the index -- the same tombstone-union last-writer-wins as socket sync. Returns 0
 * (merged), -1 (I/O / bad args / malformed), or -2 (version mismatch: an older/newer
 * bundle format), so a GUI can tell "unreadable/wrong file" from "wrong format". */
int   ais_embed_import_bundle(void *handle, const char *path);

/* Import the links in the file at PATH: a browser's bookmarks HTML, or a CSV
 * with a url column (Pocket, Instapaper, Raindrop, a spreadsheet); the record
 * shape is import.h's. MARKER (NULL to skip it) receives the batch's marker
 * key, so a GUI can show the batch; MSZ is its size (16 is enough). Returns the
 * records put (>= 0; a link already here merges into its record and still
 * counts), or -1 (bad args, unreadable, no temp file), -2 (a CSV with no url
 * column), -4 (UTF-16 text: save it as UTF-8 first), -5 (a zip, Pocket's
 * download: open it first). Blocks for the whole batch: call it off the UI
 * thread. */
long  ais_embed_import_links(void *handle, const char *path, char *marker, size_t msz);

/* The id the next new record gets (reads the index's counter). Two readings
 * around an import bound the ids it created, so a GUI can undo that import
 * alone: every id in [before, after) with ais_embed_del. -1 on error. */
long  ais_embed_next_id(void *handle);

/* Folder auto-sync: one export+import pass over a shared FOLDER (a Syncthing / cloud
 * folder). Each device owns a framed <id>.aisb; the merge is conflict-free and a
 * torn/partial peer file is rejected.
 *
 * Returns 0, or one of the AIS_FOLDER_* codes (sync.h): -2 no such folder, -3 not a
 * folder, -4 unreadable, -5 we have synced here before and our own bundle is gone
 * (an unmounted drive, an emptied share), -6 the merge applied but our bundle could
 * not be written, -7 every bundle here is from a newer ais, -8 bundles are here but
 * none is readable; -1 anything else. A front end must SHOW which -- the remedies
 * differ. FORCE (0/1) accepts the -5 folder and re-establishes it. Creates nothing. */
int   ais_embed_sync_folder(void *handle, const char *folder);
int   ais_embed_sync_folder_force(void *handle, const char *folder, int force);

/* One timeline page as "id|ts|keys|value\n" lines (ais_timeline): COUNT records,
 * newest save time first (BEFORE_ID <= 0 = from newest; COUNT <= 0 = default),
 * whose save date is within [FROM,TO] ("YYYY-MM-DD", inclusive; "" / NULL = open
 * end). "Load more" passes the id of the last row of the previous page as
 * BEFORE_ID (FROM/TO held). Free with ais_embed_free(); NULL only on bad args. */
char *ais_embed_timeline(void *handle, long before_id, int count,
                         const char *from, const char *to);

/* ais_embed_timeline restricted to the records filed under KEY (one tag): the
 * page the app's Recent shows inside a project. Same lines, paging and date
 * range. NULL on bad args, an empty KEY among them. */
char *ais_embed_timeline_key(void *handle, const char *key, long before_id,
                             int count, const char *from, const char *to);

/* The due rows (ais_due): every live record under an elapsed "due:DATE" key,
 * once each, id ascending, as the same "id|ts|keys|value\n" lines. TODAY is
 * "YYYY-MM-DD" in the host's local time, or "" / NULL for the engine's own
 * local day. Free with ais_embed_free(); NULL only on bad args. */
char *ais_embed_due(void *handle, const char *today);

/* Every distinct key as "count|key\n" lines, busiest first. Free with
 * ais_embed_free(). NULL only on bad args / allocation failure. */
char *ais_embed_tags(void *handle);

/* Keyset page of ais_embed_tags, for scrolling a large tag cloud. Emit up to
 * COUNT tags after the (AFTER_COUNT, AFTER_KEY) cursor in busiest-first order.
 * AFTER_KEY "" (or NULL) is the first page; the host reads the last "count|key"
 * row and passes both back for the next page. COUNT <= 0 = whole cloud. Free
 * with ais_embed_free(). NULL only on bad args / allocation failure. */
char *ais_embed_tags_page(void *handle, long after_count, const char *after_key,
                          int count);

/* The busiest COUNT tags beginning with PREFIX, in any case, as "count|key\n"
 * lines: what a tag field completes from per keystroke. Reads only
 * the shards a match can live in, so it costs by the keys sharing the prefix,
 * not by the index. COUNT is 1..AIS_TAGS_PREFIX_MAX (32). Free with
 * ais_embed_free(). "" when nothing starts so; NULL only on bad args /
 * allocation failure. */
char *ais_embed_tags_prefix(void *handle, const char *prefix, int count);

/* Record ID's keys as one space-separated string of encoded posting names
 * (lowercased, busiest first), not the stored KEYS field. Free with
 * ais_embed_free(). Returns "" (empty, not NULL) if the record has no keys or
 * ID is unknown/deleted; NULL only on bad args / allocation failure. */
char *ais_embed_keys(void *handle, long id);

/* ais_embed_keys for a page of rows in one pass over the keys. IDS is record
 * ids separated by blanks, at most AIS_EMBED_KEYS_MANY (512). Returns one
 * "id|keys\n" line per distinct id, ids ascending, each KEYS exactly what
 * ais_embed_keys(id) returns. Asking 100 rows one at a time walks every key's
 * list 100 times (1 s on 3,000 records under 400 keys); this walks it once.
 * Free with ais_embed_free(). NULL on bad args (an id that is not a positive
 * number, more than 512 of them) or allocation failure. */
#define AIS_EMBED_KEYS_MANY 512
char *ais_embed_keys_many(void *handle, const char *ids);

/* Resolve VALUE to the bounded text a GUI SHOWS (see ais_doc_display): a document
 * blob's CONTENT, else VALUE verbatim. Returns a freshly-allocated, NUL-terminated
 * string (free with ais_embed_free), or NULL on bad args / OOM. Hosts call this
 * instead of reading blob files, so blob resolution stays in one place. */
char *ais_embed_display(void *handle, const char *value);

/* Wipe and free a buffer returned by ais_embed_recall() / _timeline() / _tags() / _display(). */
void  ais_embed_free(char *buf);

/* How many LIVE records the index holds -- the count a front-end shows after a
 * sync, which is the only confirmation that anything arrived. Returns the count
 * (>= 0), or -1 on bad args / read error. */
long  ais_embed_count(void *handle);

/* Close the lock file's fd and free the handle. */
void  ais_embed_close(void *handle);

/* Persist DIR as the saved default index in ~/.ais/config (for a GUI's "change
 * store"), so the next run opens it. 0 on success, -1 on failure. */
int   ais_embed_default_set(const char *dir);

/* Reclaim the space of deleted records and rebuild the posting index. FORGET=0
 * keeps the deletions exportable, which is what a peer needs to learn about them;
 * FORGET=1 also strips the content hash from every tombstone, so the deletions
 * stay in force HERE but stop travelling and stop being testable against a guess.
 * A phone has no CLI, so without this the store grows forever and tags of deleted
 * records linger in the index. Safe to run unattended: atomic, and an interrupted
 * run is rolled back at the next open. With FORGET=1 warn first -- a device that
 * has not synced since can push the deleted records back. 0/-1. */
int   ais_embed_compact(void *handle, int forget);

/* Resolve the index a bare run would use (same precedence as the CLI: nearest
 * .ais/, then ~/.ais/config, then ~/.ais), writing it into OUT (size OUTSZ).
 * 0 on success, -1 on error. */
int   ais_embed_locate(char *out, size_t outsz);

#endif /* AIS_EMBED_H */
