/* store.h -- the append-only store and the writer lock.
 *
 * INDEX/store holds one record line per write:  id|ts|keys|value
 * ts is the save time ("YYYY-MM-DDThh:mm:ssZ", UTC). ids are monotonic, so each
 * id's FIRST line appears in ascending order; --add and merge append later lines
 * carrying older ids. A record may span several lines sharing one id
 * (multi-link; see ais_add). The store is the source of truth and the value->id
 * map (idempotent put scans it). Legacy v1 lines (id|keys|value, no ts) still
 * parse; their ts comes back empty.
 *
 * INDEX/next_id caches the next id; if missing or damaged it is recovered from
 * the highest id in the store, tomb, ktomb and off. Reads take no lock; writers take an exclusive flock on
 * INDEX/lock for one mutating op.
 *
 * Modules return 0/-1 (or a value/-1); only the CLI files (main.c, feed.c,
 * import.c) turn errors into die().
 */
#ifndef AIS_STORE_H
#define AIS_STORE_H

#include "ais.h"

/* Open (creating if absent) the INDEX dir A->dir, open the lock file (but take
 * NO lock -- reads are lock-free), and load/recover A->next_id. Returns 0, or
 * -1 on error (dir cannot be made, ...). */
int store_open(ais *a, const char *dir);

/* Close the handle, releasing the lock fd. No lock is held between ops and
 * next_id is saved by each write, so close does not persist next_id. */
void store_close(ais *a);

/* Writer lock for ONE mutating op: store_wlock takes an exclusive flock
 * (blocking -- a second writer waits), store_wunlock releases it. Reads never
 * lock. wlock returns 0/-1. */
int  store_wlock(ais *a);
void store_wunlock(ais *a);

/* The next id as the disk has it (recovered if the cache is absent or unusable),
 * -1 on error. For reads: A is left alone, since a writer may be using it. */
long store_peek_next_id(const ais *a);

/* (Re)load A->next_id from disk. Only a writer calls this, under the lock, so two
 * processes never assign the same id. Returns 0/-1. */
int  store_load_next_id(ais *a);

/* Persist A->next_id to INDEX/next_id. Returns 0 on success, -1 on error. */
int store_save_next_id(const ais *a);

/* Write INDEX/version = the current AIS_FORMAT_VERSION. Returns 0/-1.
 * store_open stamps a new/legacy index; compact refreshes it. */
int store_write_version(const ais *a);

/* Format the current UTC time as "YYYY-MM-DDThh:mm:ssZ" into BUF (size >=
 * AIS_TS_MAX). Sets BUF to "" and returns -1 if the clock cannot be read. */
int store_now(char *buf, size_t bufsz);

/* Would P parse as a store line's ts field? Exposed so the in-place rewrites do
 * not emit a legacy (no-ts) line whose keys field would read as a date, shifting
 * every field right and turning the value into a key. */
int store_looks_like_ts(const char *p);

/* One second after TS ("YYYY-MM-DDThh:mm:ssZ"), same form. 0, or -1 on a bad TS. */
int store_ts_next_second(const char *ts, char *out, size_t outsz);

/* Can this record be one store line, and its value one line of the merge stream?
 * 1, or 0 for content no retry stores (SAY: with the reason on stderr).
 * store_append refuses the same. */
int store_line_fits(long id, const char *ts, const char *keys, const char *value, int say);

/* Append one record line "id|ts|keys|value\n" to INDEX/store (a "" ts falls
 * back to the legacy "id|keys|value" form). A non-NULL START receives the byte
 * offset the line begins at, or -1 if it could not be determined. The store's
 * size beforehand is NOT that offset: when the tail needs closing (see the
 * comment in store_append) the line lands one byte later, and an "off" entry
 * derived from the prior size points at the healing newline -- the timeline
 * then drops a record recall still finds. Returns 0 on success, -1 on error. */
int store_append(const ais *a, long id, const char *ts,
                 const char *keys, const char *value, long *start);

/* fgets with zero bytes dropped, and *ZEROS (may be NULL) set to 1 plus the
 * place in BUF where the first was, or 0 when there was none. No line AIS writes
 * holds one, but a power cut can leave a file its new length with zeros for some
 * of its bytes. */
char *store_gets(char *buf, size_t sz, FILE *fp, int *zeros);

/* The next WHOLE line of a side file (tomb, ktomb, katt, edits, a posting list):
 * a line with zeros in it, with no newline, or longer than BUF is skipped. What
 * is left of a damaged one can name another record ("12" of "123"), a shorter
 * key or a shorter value. NULL at the end. */
char *store_side_gets(char *buf, size_t sz, FILE *fp);

/* Open a side file to append one line. A torn end (no newline), which readers
 * skip, is first cut off, so the new line does not join it. NULL on error. */
FILE *store_side_append(const char *path);

/* Close a file that was written: 0 only when all of it was. A write that failed
 * earlier empties the buffer, and fclose alone then answers 0 for a cut file. */
int store_side_close(FILE *fp);

/* Read one line into BUF. 1 = a whole line, 0 = EOF, -1 = the line was longer
 * than the buffer, whose remainder is DROPPED rather than handed back. fgets
 * alone cannot say which happened: under it an over-long line comes back as TWO
 * and the tail parses as a record the input never contained. Every reader of
 * untrusted lines uses this and refuses the -1. */
int store_read_line(char *buf, size_t sz, FILE *fp);

/* Scan the store for a line whose value field exactly equals VALUE.
 * On match, store its id in *out_id and return 1. Return 0 if not found,
 * -1 on error. (The store IS the value->id map; this is the idempotency scan.) */
int store_find_value(const ais *a, const char *value, long *out_id);

/* Callback for store_each_record(): one parsed store line. TS, KEYS and VALUE
 * point into a bounded line buffer valid only for the call (TS is "" for a
 * legacy v1 line). Return 0 to continue, negative to stop early. */
typedef int (*store_rec_cb)(long id, const char *ts, const char *keys,
                            const char *value, void *ctx);

/* Stream every store line in order through CB. Returns 0, the callback's stop
 * code, or -1 on error. */
int store_each_record(const ais *a, store_rec_cb cb, void *ctx);

/* As store_rec_cb, plus OFF: the byte offset of the line in the store. A caller
 * that wants the record back later keeps the offset and re-reads it with
 * store_record_at, instead of holding a copy of the value. */
typedef int (*store_off_cb)(long id, long off, const char *ts, const char *keys,
                            const char *value, void *ctx);

/* store_each_record, reporting each line's offset. store_each_record is a thin
 * wrapper over this one, so there is a single scan loop. */
int store_each_record_off(const ais *a, store_off_cb cb, void *ctx);

/* Recompute next_id: one past the highest id in the store, tomb or ktomb, or the
 * number of "off" slots if that is higher. Returns the value (>= 1) on success, -1 on error. */
long store_recover_next_id(const ais *a);

/* --- record fast path: the id->offset index ("off") and multi-line set -----
 * Pure accelerators, rebuildable from the store. ais_record falls back to a
 * full scan whenever they are absent, stale, or the id is multi-line, so they
 * can never return wrong data (store_value_at re-checks the line's id). */

/* Write one "off" entry to an OPEN handle (offset < 0 => the absent sentinel).
 * compact uses this to rebuild "off" in one pass. */
void off_write(FILE *fp, long offset);

/* Append one "off" entry to INDEX/off (offset < 0 => sentinel). 0 or -1. */
int  off_append(const ais *a, long offset);

/* Is INDEX/off exactly NEXT_ID-1 entries long, i.e. safe to append to? A fresh
 * index (no records) is consistent; a pre-"off" index is not. A writer passes
 * A->next_id, a read what store_peek_next_id answered. 1/0. */
int  off_consistent(const ais *a, long next_id);
/* An in-place rewrite changed one line's length by DELTA bytes at FROM: move
 * every offset past it. Sentinels stay. 0, or -1 (the caller then drops "off"). */
int  off_shift(const ais *a, long from, long delta);

/* Look up id's first-line offset in INDEX/off. 1 + sets *offset; 0 if absent
 * (sentinel / short file / no off); -1 on error. */
int  off_get(const ais *a, long id, long *offset);

/* Emit the value of the store line at byte OFFSET, but only if that line's id
 * equals ID (else the offset is stale). 1 served, 0 mismatch/empty, -1 error. */
int  store_value_at(const ais *a, long id, long offset, ais_val_cb cb, void *ctx);

/* Resolve a SINGLE-LINE record by scanning forward from the line this handle
 * resolved last (the seq_off/seq_id cursor in the handle), restarting from the
 * top when the cursor is absent, at or past ID, or no longer matches the store.
 * Recall emits ids ascending and the store is physically in id order, so a run
 * of n ids costs one store pass in total, where a scan per id cost n passes --
 * that was recall running 80x behind --dump on the same 10k index whenever
 * "off" was absent (a key attach drops it; only compact rebuilds it). Serves
 * only a line whose id equals ID, so a stale cursor is slow, never wrong.
 * 1 served, 0 miss (caller falls back to the full scan), -1 error. */
int  store_value_seq(ais *a, long id, ais_val_cb cb, void *ctx);

/* Parse the WHOLE record (id|ts|keys|value) at byte OFFSET and forward it to CB,
 * but only if that line's id equals ID: one row read without a scan (the
 * timeline's rows, ais_row). 1 served, 0 mismatch/stale, -1 error. */
int  store_record_at(const ais *a, long id, long offset, store_rec_cb cb, void *ctx);

/* The "multi" set: ids carrying more than one value line (ais_add). */
int  multi_append(const ais *a, long id);
int  multi_contains(const ais *a, long id);   /* 1 yes, 0 no, -1 error */

/* Two longs, for qsort and bsearch over a block of ids. */
int  store_id_cmp(const void *pa, const void *pb);

/* The ids of "multi" in memory, sorted, each once, with a mark a pass sets on
 * the ones it has met. One block sized by the file, 4.5 B for each of its
 * bytes, which the caller frees through ID; N is 0, and ID may be NULL, when
 * "multi" is absent or damaged, or there is no memory. */
struct multi_ids { int n; long *id; unsigned char *seen; };
void multi_ids_load(const ais *a, struct multi_ids *m);
/* The same set read from the store, for a pass that met a further line "multi"
 * does not name: every id with a line at or below the highest id before it, as
 * multi_heal finds them. Replaces M's block. Two passes. 0, or -1. */
int  multi_ids_derive(const ais *a, struct multi_ids *m);

/* Rebuild "multi" from the store, at open, if it is damaged (multi_contains then
 * says yes for every id: a scan per record, and a sync asks for each), empty, or
 * without the id of a further value the store ends in. Returns 0/-1. */
int  multi_heal(ais *a);

/* Stable content hash of a record's VALUE -- its cross-device identity for merge
 * (put dedups by value; keys are labels). FNV-1a 64-bit, hex, 16 chars + NUL.
 * NOT a security hash. Same value -> the same hash on any device. */
void content_hash(const char *value, char out[17]);

#endif /* AIS_STORE_H */
