/* feed.h -- bulk feeding values into the index (the CLI put aspect),
 * kept out of main.c so the dispatcher stays linear. */
#ifndef AIS_FEED_H
#define AIS_FEED_H

#include "ais.h"
#include "doc.h"   /* ais_blobmap */

/* File each non-empty stdin line, verbatim, as a value under KEYS. */
void feed_stdin(ais *a, const char *keys);

/* Interactive feed: read each value from stdin and prompt the terminal for keys
 * per value (added to BASE, which may be empty), then put it. Keys are read from
 * /dev/tty -- or from $AIS_TTY (a file) if set, for scripting and testing. */
void feed_interactive(ais *a, const char *base);

/* Import "KEY... -v VALUE" lines (the pre-v2 "keys|value" form is read with a
 * warning) and the merge verbs B| E| A| M| C| D| K| T| from stdin (the inverse
 * of dump).
 * Blank lines and lines starting with '#' are skipped; idempotent via ais_put.
 * Returns how many records a failed write kept out (0: all are here; the same
 * stream again completes it), or -1 for an input refused whole. */
long feed_import(ais *a);

/* Like feed_import, but read from IN (any FILE* -- a socket stream or an in-memory
 * buffer for the sync transport), not just stdin. */
long feed_import_from(ais *a, FILE *in);

/* feed_import_from with a blob map: any document body whose name was already
 * taken here by a DIFFERENT body lands under another name, and MAP carries that
 * so the arriving records repoint at the body they were exported with. Pass NULL
 * when there are no blobs in the stream. */
long feed_import_from_map(ais *a, FILE *in, ais_blobmap *map);

/* feed_import_from reporting through the arguments instead of stderr: returns
 * the records put and adds skips to *SKIPPED. The foreign importers (import.c)
 * spool synthesized A| lines through this, so their puts share --import's
 * batched one-lock store pass instead of scanning the store once per record. */
long feed_import_stream(ais *a, FILE *in, long *skipped);

/* The one-line "imported N[, skipped M]" report, on stderr, shared by every
 * importer. */
void feed_import_report(long n, long skipped);

/* Write the merge/export stream to OUT: B| document bodies, E| edits, A| (with M|
 * and C|) live records, then D| tombstones, K| detaches and T| attaches. The
 * inverse of merge-aware import; what --export serves. */
void feed_export(ais *a, FILE *out);

/* feed_export with a ceiling on the DOCUMENT bytes it writes (0 = none), checked
 * as it goes: a bundle is assembled in memory, so an after-the-fact check means
 * allocating the whole of a huge blobs/ before refusing it -- an OOM kill on a
 * phone. A document past the cap is skipped with a note on stderr and the stream
 * continues; returns 0. */
int  feed_export_capped(ais *a, FILE *out, size_t blob_cap);

/* A tag sync's stream (MERGE.md, "A tag sync"): the live records carrying KEY,
 * undetached, each as `A|<line ts>|KEY|value` with KEY as its only key, their
 * further links as M|, and before them the B| bodies of the documents among
 * them. No E|, D|, K|, T| or C| line, and no locked value (`aisc:`). OUT NULL
 * counts without writing. *RECORDS gets the records written and *LOCKED those
 * held back as locked; either may be NULL. A document whose body is not on
 * disk is neither written nor counted. BLOB_CAP as in feed_export_capped.
 * 0, or -1 when out of memory or for a KEY ais_scope_key_ok refuses; a store
 * that cannot be read counts as empty, as it does for feed_export. */
int  feed_export_scoped(ais *a, FILE *out, size_t blob_cap, const char *key,
                        long *records, long *locked);

/* Hands feed_import_scoped the body of an arriving document: place the one the
 * payload carried as REL ("blobs/NAME") and write the name it now has here to
 * OUTREL. Non-zero when the payload held no such body. Called with OUTREL NULL
 * it takes a body back: REL is then the name a call gave, and that file is
 * removed. */
typedef int (*feed_blob_take)(void *ctx, const char *rel, char *outrel, size_t outsz);

/* Merge a tag sync's stream: an A| line whose keys hold KEY is filed under KEY
 * alone (ais_merge_put_key), an M| line goes to a record that carries KEY here
 * (ais_merge_addval_key), and every other line is dropped, as is a locked value
 * and a document whose body TAKE cannot supply (TAKE NULL: every document).
 * A line whose value this index edited after the line's time is dropped.
 * A body is taken back when no live record holds its value once its line is
 * merged, so a refused line leaves no file.
 * *CREATED gets the new records and *TAGGED the existing ones that gained KEY or
 * came back; either may be NULL. 0, or -1 on bad arguments and when a record
 * could not be written. */
int  feed_import_scoped(ais *a, FILE *in, const char *key, feed_blob_take take,
                        void *take_ctx, long *created, long *tagged);

/* Like feed_import, but confirm each record first: show "keys | value" and read
 * a [y/N] answer from the terminal (/dev/tty, or $AIS_TTY for scripting/tests).
 * Only y/Y takes the record; N -- the default, including a bare Enter -- skips.
 * Records arrive on stdin, answers on the tty, so the two streams stay separate. */
void feed_import_interactive(ais *a);

/* Store a single value ENCRYPTED under KEYS (the "aisc:" marker). The secret is
 * read from the terminal with echo off -- or from stdin if FROM_STDIN -- never
 * from argv, so it cannot leak via ps or shell history. Prompts for a
 * passphrase, encrypts (secret_encrypt), puts the value, prints the new id. */
void feed_encrypt(ais *a, const char *keys, int from_stdin);

/* Mode 2 of -e: store a (possibly large, multi-line) DOCUMENT encrypted. Reads
 * the whole document from stdin, prompts for a passphrase, encrypts it to a blob
 * (blobs/<ts>~<8hex>.aisc), and stores an "aisc:@<relpath>" reference under
 * KEYS -- for a secret too big to inline (a recovery-code sheet, a config, a password list). */
void feed_encrypt_doc(ais *a, const char *keys);

/* doc: read a (possibly large, multi-line) document from stdin, save it as a
 * blob file <index>/blobs/<ts>~<8hex>.txt, and put that relative path as a value
 * under KEYS. The engine stores only the path; the bytes live in the file. */
void feed_doc(ais *a, const char *keys);

#endif /* AIS_FEED_H */
