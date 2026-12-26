/* compact.c -- tombstones and streaming compaction. See compact.h. */
#define _DEFAULT_SOURCE      /* mkdir, lstat, strtok_r, dirent */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "common.h"
#include "compact.h"
#include "doc.h"        /* ais_doc_discard: a dropped line's blob goes with it */
#include "log.h"        /* debug: report a recovered idx/ */
#include "key.h"      /* ktomb and katt compare keys in key_encode() form */
#include "post.h"
#include "store.h"
#include "win.h"          /* lstat/mkdir shims on native Windows; empty on POSIX */

/* Build "<dir>/<name>" into OUT. Returns 0, or -1 if it would not fit. */
static int compact_path(const ais *a, const char *name, char *out, size_t outsz)
{
    int n = snprintf(out, outsz, "%s/%s", a->dir, name);
    if (n < 0 || (size_t)n >= outsz)
        return -1;
    return 0;
}

/* Tombstone id with the delete-time TS and the record's content HASH (either may
 * be ""). Format: "id|ts|hash" (v2). Legacy "id"-only lines still read: atol
 * takes the leading id, and a v1 entry's empty ts/hash sort as oldest and are not
 * exportable. The hash makes a deletion portable and compaction-proof for merge. */
int tomb_append(const ais *a, long id, const char *ts, const char *hash)
{
    char path[AIS_PATH_MAX];
    FILE *fp;

    if (compact_path(a, "tomb", path, sizeof(path)) != 0)
        return -1;
    fp = store_side_append(path);
    if (fp == NULL)
        return -1;
    fprintf(fp, "%ld|%s|%s\n", id, ts ? ts : "", hash ? hash : "");
    if (store_side_close(fp) != 0)
        return -1;
    return 0;
}

int tomb_contains(const ais *a, long id)
{
    char path[AIS_PATH_MAX];
    char line[64];   /* "id|ts|hash" is at most 58 bytes */
    FILE *fp;
    int found = 0;

    if (compact_path(a, "tomb", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "r");
    if (fp == NULL)
        return (errno == ENOENT) ? 0 : -1;

    while (store_side_gets(line, sizeof(line), fp) != NULL) {
        if (atol(line) == id) {
            found = 1;
            break;
        }
    }
    fclose(fp);
    return found;
}

/* Stream each tomb entry (id, ts, hash) through CB in file order. ts/hash come back
 * "" for a legacy v1 entry. Returns 0, the callback's stop code, or -1 on error. */
int tomb_each(const ais *a, tomb_cb cb, void *ctx)
{
    char path[AIS_PATH_MAX], line[AIS_LINE_MAX];
    FILE *fp;
    int rc = 0;

    if (compact_path(a, "tomb", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "r");
    if (fp == NULL)
        return (errno == ENOENT) ? 0 : -1;
    while (store_side_gets(line, sizeof(line), fp) != NULL) {
        char *t, *h, *nl;
        long id = atol(line);
        nl = strchr(line, '\n');
        if (nl != NULL)
            *nl = '\0';
        t = strchr(line, '|');
        if (t != NULL) {
            *t++ = '\0';
            h = strchr(t, '|');
            if (h != NULL) *h++ = '\0';
            else h = (char *)"";
        } else {
            t = (char *)"";
            h = (char *)"";
        }
        rc = cb(id, t, h, ctx);
        if (rc != 0)
            break;
    }
    fclose(fp);
    return rc;
}

static int tomb_ids_cb(long id, const char *ts, const char *hash, void *ctx)
{
    struct tomb_ids *t = ctx;

    (void)ts; (void)hash;
    if (t->n >= t->cap) { t->over = 1; return -2; }
    t->id[t->n++] = id;
    return 0;
}

static int tomb_count_cb(long id, const char *ts, const char *hash, void *ctx)
{
    (void)id; (void)ts; (void)hash;
    ++*(long *)ctx;
    return 0;
}

const struct tomb_ids *tomb_ids_load(const ais *a, struct tomb_ids *t)
{
    int dead = tomb_active(a), fitted = 0;

    if (dead == 0)
        return NULL;
    t->n = 0; t->over = 0;
    if (t->id == NULL) {                     /* a block the size of the tomb */
        long lines = 0;
        t->cap = 0;
        if (dead > 0 && tomb_each(a, tomb_count_cb, &lines) == 0 && lines > 0 &&
            lines <= INT_MAX && (t->id = malloc((size_t)lines * sizeof(long))) != NULL)
            t->cap = (int)lines;
        fitted = (t->cap > 0);
    }
    if (dead < 0 || t->cap <= 0 || tomb_each(a, tomb_ids_cb, t) == -1)
        t->over = 1;
    else if (fitted)
        t->over = 0;                         /* a line added since the count: the
                                              * tomb as it was then, not a scan
                                              * of the file for every id */
    if (t->n > 0)
        qsort(t->id, (size_t)t->n, sizeof(long), store_id_cmp);
    return t;
}

int tomb_ids_in(const struct tomb_ids *t, long id)
{
    return bsearch(&id, t->id, (size_t)t->n, sizeof(long), store_id_cmp) != NULL;
}

int tomb_ids_has(const ais *a, const struct tomb_ids *t, long id)
{
    return t->over ? tomb_contains(a, id) == 1 : tomb_ids_in(t, id);
}

/* Copy id's delete-ts into TS (the LAST matching entry = latest append; "" for a
 * legacy v1 entry or none). Returns 1 if id is tombstoned, 0 if not, -1 on error. */
int tomb_lookup(const ais *a, long id, char *ts, size_t tsz)
{
    char path[AIS_PATH_MAX], line[AIS_LINE_MAX];
    FILE *fp;
    int found = 0;

    if (ts != NULL && tsz > 0)
        ts[0] = '\0';
    if (compact_path(a, "tomb", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "r");
    if (fp == NULL)
        return (errno == ENOENT) ? 0 : -1;
    while (store_side_gets(line, sizeof(line), fp) != NULL) {
        char *t, *h, *nl;
        if (atol(line) != id)
            continue;
        found = 1;
        nl = strchr(line, '\n');
        if (nl != NULL) *nl = '\0';
        t = strchr(line, '|');
        if (t != NULL) {
            t++;
            h = strchr(t, '|');
            if (h != NULL) *h = '\0';            /* drop the hash field */
            if (ts != NULL && tsz > 0) {
                strncpy(ts, t, tsz - 1);
                ts[tsz - 1] = '\0';
            }
        }
    }
    fclose(fp);
    return found;
}

/* Copy the delete-ts of the LAST entry carrying HASH into TS, and its id into IDP.
 * The hash is what makes a deletion portable: after a compaction the record's
 * store line is gone, so its id resolves to nothing and only the hash can still
 * answer "was this value deleted here?". Empty/legacy (v1) entries carry no hash
 * and never match. Returns 1 found, 0 not, -1 on error. Mirrors tomb_lookup. */
int tomb_lookup_hash(const ais *a, const char *hash, char *ts, size_t tsz, long *idp)
{
    char path[AIS_PATH_MAX], line[AIS_LINE_MAX];
    FILE *fp;
    int found = 0;

    if (ts != NULL && tsz > 0)
        ts[0] = '\0';
    if (hash == NULL || hash[0] == '\0')
        return 0;
    if (compact_path(a, "tomb", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "r");
    if (fp == NULL)
        return (errno == ENOENT) ? 0 : -1;
    while (store_side_gets(line, sizeof(line), fp) != NULL) {
        char *t, *h, *nl;
        long id = atol(line);
        nl = strchr(line, '\n');
        if (nl != NULL) *nl = '\0';
        t = strchr(line, '|');
        if (t == NULL) continue;             /* legacy "id" only: no hash to match */
        *t++ = '\0';
        h = strchr(t, '|');
        if (h == NULL) continue;
        *h++ = '\0';
        if (strcmp(h, hash) != 0) continue;
        found = 1;                            /* keep going: the LAST match is the latest */
        if (idp != NULL) *idp = id;
        if (ts != NULL && tsz > 0) { strncpy(ts, t, tsz - 1); ts[tsz - 1] = '\0'; }
    }
    fclose(fp);
    return found;
}

/* Remove every tomb entry carrying HASH -- the value is being saved again, and a
 * retained delete fact for it would export as a D| that kills the new record on
 * every peer. Returns 0 (including when nothing matched), or -1 on error. */
int tomb_remove_hash(const ais *a, const char *hash)
{
    char path[AIS_PATH_MAX], tmp[AIS_PATH_MAX], orig[AIS_LINE_MAX], work[AIS_LINE_MAX];
    FILE *in, *out;
    long kept = 0;
    int removed = 0;

    if (hash == NULL || hash[0] == '\0')
        return 0;
    if (compact_path(a, "tomb", path, sizeof(path)) != 0)
        return -1;
    in = fopen(path, "r");
    if (in == NULL)
        return (errno == ENOENT) ? 0 : -1;
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) {
        fclose(in);
        return -1;
    }
    out = fopen(tmp, "w");
    if (out == NULL) {
        fclose(in);
        return -1;
    }
    while (store_side_gets(orig, sizeof(orig), in) != NULL) {
        char *t, *h, *nl;
        strncpy(work, orig, sizeof(work) - 1);
        work[sizeof(work) - 1] = '\0';
        nl = strchr(work, '\n');
        if (nl != NULL) *nl = '\0';
        t = strchr(work, '|');
        h = (t != NULL) ? strchr(t + 1, '|') : NULL;
        if (h != NULL && strcmp(h + 1, hash) == 0) { removed = 1; continue; }
        fputs(orig, out);
        kept++;
    }
    fclose(in);
    if (store_side_close(out) != 0) { unlink(tmp); return -1; }
    if (!removed)   { unlink(tmp); return 0; }
    if (kept == 0)  { unlink(tmp); unlink(path); return 0; }
    if (rename(tmp, path) != 0) { unlink(tmp); return -1; }
    return 0;
}

/* Remove every tomb entry for ID (rewrite the file) -- resurrect the record. Returns 0
 * (including when ID was not present), or -1 on error. Mirrors ktomb_remove. */
int tomb_remove(const ais *a, long id)
{
    char path[AIS_PATH_MAX], tmp[AIS_PATH_MAX], orig[AIS_LINE_MAX];
    FILE *in, *out;
    long kept = 0;
    int removed = 0;

    if (compact_path(a, "tomb", path, sizeof(path)) != 0)
        return -1;
    in = fopen(path, "r");
    if (in == NULL)
        return (errno == ENOENT) ? 0 : -1;
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) {
        fclose(in);
        return -1;
    }
    out = fopen(tmp, "w");
    if (out == NULL) {
        fclose(in);
        return -1;
    }
    while (store_side_gets(orig, sizeof(orig), in) != NULL) {
        if (atol(orig) == id) { removed = 1; continue; }
        fputs(orig, out);
        kept++;
    }
    fclose(in);
    if (store_side_close(out) != 0) { unlink(tmp); return -1; }
    if (!removed)   { unlink(tmp); return 0; }
    if (kept == 0)  { unlink(tmp); unlink(path); return 0; }
    if (rename(tmp, path) != 0) { unlink(tmp); return -1; }
    return 0;
}

/* Parse a ktomb/katt line IN PLACE: "id|ts|hash|key" (or legacy "id|key"). Returns the id
 * (>= 0), sets the TSP/HP/KP out-pointers to the fields (ts/hash "" for a legacy line), or -1 if
 * there is no key field. Keys never contain '|' (key_encode), nor do ts/hash. */
static long kfile_parse(char *line, const char **tsp, const char **hp, const char **kp)
{
    char *b1, *b2, *b3, *e;

    *tsp = ""; *hp = "";
    b1 = strchr(line, '|');
    if (b1 == NULL)
        return -1;
    *b1 = '\0';
    b2 = strchr(b1 + 1, '|');
    if (b2 == NULL) {
        *kp = b1 + 1;                        /* legacy "id|key" */
    } else {
        b3 = strchr(b2 + 1, '|');
        if (b3 == NULL)
            return -1;                       /* malformed "id|ts|hash" (no key) */
        *b2 = '\0'; *b3 = '\0';
        *tsp = b1 + 1; *hp = b2 + 1; *kp = b3 + 1;
    }
    e = (char *)*kp + strlen(*kp);
    while (e > *kp && (e[-1] == '\n' || e[-1] == '\r'))
        *--e = '\0';
    return atol(line);
}

/* The (id, key) of a ktomb/katt line WITHOUT modifying or copying it. The id is
 * the leading integer; the key is the field after the THIRD '|' ("id|ts|hash|key")
 * or after the only one (legacy "id|key") -- not the last bar, which on a
 * hand-edited line with four would part company with kfile_parse. Like
 * kfile_parse, a line with no key field is rejected with -1 so the caller keeps it
 * untouched. *KP points INTO LINE and is not nul-terminated; its length comes back
 * in KLEN, any trailing newline already trimmed.
 *
 * No copy, so the rewrite path needs no second AIS_LINE_MAX buffer: kfile_remove
 * sits under the primary save path (katt_set), whose chain has to fit the 512 KB
 * thread stack the FFI seam runs on. */
static long kfile_peek(const char *line, const char **kp, size_t *klen)
{
    const char *bars[3], *p, *k, *e;
    int n = 0;

    for (p = line; *p != '\0'; p++)
        if (*p == '|') {
            if (n < 3)
                bars[n] = p;
            n++;
        }
    if (n == 1)
        k = bars[0] + 1;                     /* legacy "id|key" */
    else if (n >= 3)
        k = bars[2] + 1;                     /* "id|ts|hash|key" */
    else
        return -1;                           /* no key field */
    e = k + strlen(k);
    while (e > k && (e[-1] == '\n' || e[-1] == '\r'))
        e--;
    *kp = k;
    *klen = (size_t)(e - k);
    return atol(line);
}

/* A key outside ASCII in ktomb: did a release up to 0.3.48 write this entry? It held
 * two spellings for two keys, so its entry takes off the one it names. An entry made
 * since takes off the key, and has a 0 before the id, which every release reads as
 * the same number. */
static int kfile_older(const char *line)
{
    const char *k;
    size_t n;

    return line[0] != '0' && key_beyond_ascii(line) && kfile_peek(line, &k, &n) >= 0 &&
           n <= AIS_KEY_NAME_MAX && key_beyond_ascii(k);
}

/* Keys are compared in their key_encode() form throughout this file: that is the
 * identity the postings use, so a detach of "doc" matches a stored "Doc" (under a raw
 * strcmp it does not, and compaction RESURRECTS the removed key). They are stored as
 * key_encode_v1 has them, the name an older release knows the key by when the line
 * reaches it, in a sync or in a shared folder; either encoding folds the '|' that
 * would otherwise split the line itself. */
static int kfile_is(const char *k, size_t klen, const char *enc)
{
    char raw[AIS_KEY_MAX], e[AIS_KEY_MAX];

    if (strlen(enc) != klen || klen >= sizeof raw)
        return 0;                            /* encoding keeps the length */
    if (memcmp(k, enc, klen) == 0)
        return 1;
    memcpy(raw, k, klen);
    raw[klen] = '\0';
    return key_beyond_ascii(raw) && key_encode(raw, e, sizeof e) == 0 && strcmp(e, enc) == 0;
}

static int kfile_append(const ais *a, const char *file, long id, const char *ts,
                        const char *hash, const char *key, int whole)
{
    char path[AIS_PATH_MAX];
    char enc[AIS_KEY_MAX];
    FILE *fp;

    if (key_encode_v1(key, enc, sizeof enc) != 0)
        return -1;
    if (compact_path(a, file, path, sizeof(path)) != 0)
        return -1;
    fp = store_side_append(path);
    if (fp == NULL)
        return -1;
    fprintf(fp, "%s%ld|%s|%s|%s\n", whole && key_beyond_ascii(enc) ? "0" : "",
            id, ts ? ts : "", hash ? hash : "", enc);
    if (store_side_close(fp) != 0)
        return -1;
    return 0;
}

static int kfile_each(const ais *a, const char *file, ktomb_cb cb, void *ctx)
{
    char path[AIS_PATH_MAX], line[AIS_LINE_MAX];
    FILE *fp;
    int rc = 0;

    if (compact_path(a, file, path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "r");
    if (fp == NULL)
        return (errno == ENOENT) ? 0 : -1;
    while (store_side_gets(line, sizeof(line), fp) != NULL) {
        const char *ts, *h, *k;
        long id = kfile_parse(line, &ts, &h, &k);
        if (id < 0 || k == NULL)
            continue;
        rc = cb(id, ts, h, k, ctx);
        if (rc != 0)
            break;
    }
    fclose(fp);
    return rc;
}

static int kfile_contains(const ais *a, const char *file, long id, const char *key)
{
    char path[AIS_PATH_MAX];
    char line[AIS_LINE_MAX];
    char enc[AIS_KEY_MAX];
    FILE *fp;
    int found = 0;

    if (key_encode(key, enc, sizeof enc) != 0)
        return -1;

    if (compact_path(a, file, path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "r");
    if (fp == NULL)
        return (errno == ENOENT) ? 0 : -1;

    while (store_side_gets(line, sizeof(line), fp) != NULL) {
        const char *ts, *h, *k = NULL;
        if (kfile_parse(line, &ts, &h, &k) == id && k != NULL &&
            kfile_is(k, strlen(k), enc)) {
            found = 1;
            break;
        }
    }
    fclose(fp);
    return found;
}

static int pair_cmp(const void *pa, const void *pb)
{
    const long *a = pa, *b = pb;

    if (a[0] != b[0])
        return (a[0] < b[0]) ? -1 : 1;
    return (a[1] < b[1]) ? -1 : (a[1] > b[1]);
}

int ktomb_set_open(const ais *a, struct ktomb_set *k)
{
    char path[AIS_PATH_MAX], line[AIS_LINE_MAX];
    long lines = 0;

    k->fp = NULL; k->pair = NULL; k->n = 0; k->over = 0;
    if (compact_path(a, "ktomb", path, sizeof(path)) != 0)
        return -1;
    k->fp = fopen(path, "r");
    if (k->fp == NULL)
        return (errno == ENOENT) ? 0 : -1;
    while (store_side_gets(line, sizeof(line), k->fp) != NULL)
        lines++;
    if (lines == 0) {
        ktomb_set_close(k);
        return 0;
    }
    if (lines <= INT_MAX / 2)
        k->pair = malloc((size_t)lines * 2 * sizeof(long));
    if (k->pair == NULL) {
        k->over = 1;
        return 1;
    }
    rewind(k->fp);
    for (;;) {
        const char *ts, *h, *key = NULL;
        long at = ftell(k->fp), id;

        if (store_side_gets(line, sizeof(line), k->fp) == NULL)
            break;
        id = kfile_parse(line, &ts, &h, &key);
        if (id < 0 || key == NULL || k->n >= lines)
            continue;
        k->pair[2 * k->n] = id;
        k->pair[2 * k->n + 1] = at;
        k->n++;
    }
    qsort(k->pair, (size_t)k->n, 2 * sizeof(long), pair_cmp);
    return 1;
}

int ktomb_set_has(const ais *a, struct ktomb_set *k, long id, const char *key)
{
    char line[AIS_LINE_MAX], enc[AIS_KEY_MAX];
    int lo = 0, hi = k->n;

    if (k->over)
        return ktomb_contains(a, id, key);
    while (lo < hi) {                        /* the first line of ID */
        int mid = lo + (hi - lo) / 2;
        if (k->pair[2 * mid] < id)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == k->n || k->pair[2 * lo] != id)
        return 0;
    if (key_encode(key, enc, sizeof enc) != 0)
        return -1;
    for (; lo < k->n && k->pair[2 * lo] == id; lo++) {
        const char *ts, *h, *f = NULL;

        if (fseek(k->fp, k->pair[2 * lo + 1], SEEK_SET) != 0 ||
            store_side_gets(line, sizeof(line), k->fp) == NULL)
            return -1;
        if (kfile_parse(line, &ts, &h, &f) == id && f != NULL && kfile_is(f, strlen(f), enc))
            return 1;
    }
    return 0;
}

void ktomb_set_close(struct ktomb_set *k)
{
    if (k->fp != NULL)
        fclose(k->fp);
    free(k->pair);
    k->fp = NULL; k->pair = NULL; k->n = 0;
}

/* Like kfile_contains, but also copies the ts of (ID,KEY) into TS (the latest;
 * "" for a legacy no-ts entry). Returns 1 if the
 * pair is recorded, 0 if not, -1 on error. Lets an attach and a detach LWW. */
static int kfile_lookup(const ais *a, const char *file, long id, const char *key,
                        char *ts, size_t tsz)
{
    char path[AIS_PATH_MAX];
    char line[AIS_LINE_MAX];
    char enc[AIS_KEY_MAX];
    FILE *fp;
    int found = 0;

    if (key_encode(key, enc, sizeof enc) != 0)
        return -1;

    if (ts != NULL && tsz > 0)
        ts[0] = '\0';
    if (compact_path(a, file, path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "r");
    if (fp == NULL)
        return (errno == ENOENT) ? 0 : -1;

    while (store_side_gets(line, sizeof(line), fp) != NULL) {
        const char *kts, *h, *k = NULL;
        if (kfile_parse(line, &kts, &h, &k) == id && k != NULL &&
            kfile_is(k, strlen(k), enc)) {
            found = 1;                        /* keep scanning: the latest wins */
            if (ts != NULL && tsz > 0 && kts != NULL && strcmp(kts, ts) > 0) {
                strncpy(ts, kts, tsz - 1);
                ts[tsz - 1] = '\0';
            }
        }
    }
    fclose(fp);
    return found;
}

/* Drop (ID,KEY), or every entry for ID when KEY is NULL. Returns 0 (including
 * when nothing matched), or -1 on error. */
static int kfile_remove(const ais *a, const char *file, long id, const char *key)
{
    char path[AIS_PATH_MAX], tmp[AIS_PATH_MAX];
    char orig[AIS_LINE_MAX];
    char enc[AIS_KEY_MAX];
    FILE *in, *out;
    long kept = 0;
    int removed = 0;

    if (key != NULL && key_encode(key, enc, sizeof enc) != 0)
        return -1;
    if (compact_path(a, file, path, sizeof(path)) != 0)
        return -1;
    in = fopen(path, "r");
    if (in == NULL)
        return (errno == ENOENT) ? 0 : -1;   /* nothing to remove */

    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) {
        fclose(in);
        return -1;
    }
    out = fopen(tmp, "w");
    if (out == NULL) {
        fclose(in);
        return -1;
    }
    while (store_side_gets(orig, sizeof(orig), in) != NULL) {
        const char *k = NULL;
        size_t klen = 0;
        /* matched in place; the line is emitted verbatim, so nothing may write to it */
        if (kfile_peek(orig, &k, &klen) == id && k != NULL &&
            (key == NULL || kfile_is(k, klen, enc))) {
            removed = 1;
            continue;                                /* drop this pair */
        }
        fputs(orig, out);
        kept++;
    }
    fclose(in);
    if (store_side_close(out) != 0) {
        unlink(tmp);
        return -1;
    }
    if (!removed) {                  /* pair not present: leave the file as it was */
        unlink(tmp);
        return 0;
    }
    if (kept == 0) {                 /* emptied: drop the file */
        unlink(tmp);
        unlink(path);
        return 0;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* Re-key every hash-bearing entry for ID to HASH -- the record's first value
 * changed under --set, and the hash is the name a K|/T| travels under. Left
 * alone, the entries kept naming a value no peer holds any more, so a detach
 * or re-attach made before the edit never reached the record the peers now
 * have. Legacy "id|key" lines carry no hash and stay as they are. One rewrite,
 * temp+rename, as kfile_replace. Returns 0 (including when nothing named ID),
 * or -1 on error. */
static int kfile_rehash(const ais *a, const char *file, long id, const char *hash)
{
    char path[AIS_PATH_MAX], tmp[AIS_PATH_MAX];
    char orig[AIS_LINE_MAX], work[AIS_LINE_MAX];
    FILE *in, *out;
    int changed = 0;

    if (compact_path(a, file, path, sizeof(path)) != 0)
        return -1;
    in = fopen(path, "r");
    if (in == NULL)
        return (errno == ENOENT) ? 0 : -1;
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) {
        fclose(in);
        return -1;
    }
    out = fopen(tmp, "w");
    if (out == NULL) {
        fclose(in);
        return -1;
    }
    while (store_side_gets(orig, sizeof(orig), in) != NULL) {
        const char *ts, *h, *k;
        snprintf(work, sizeof work, "%s", orig);
        if (kfile_parse(work, &ts, &h, &k) == id && h[0] != '\0' && strcmp(h, hash) != 0) {
            fprintf(out, "%s|%s|%s|%s\n", work, ts, hash, k);   /* the id as it was */
            changed = 1;
            continue;
        }
        fputs(orig, out);
    }
    fclose(in);
    if (store_side_close(out) != 0) { unlink(tmp); return -1; }
    if (!changed)         { unlink(tmp); return 0; }
    if (rename(tmp, path) != 0) { unlink(tmp); return -1; }
    return 0;
}

/* Replace the entry for (ID, KEY) in ONE rewrite: a temp file holding every OTHER
 * line plus the new one, renamed over the original, so the file only ever holds
 * the old entry or the new one. kfile_remove then kfile_append would lose the pair
 * to a crash between the two, and katt is real, non-rebuildable data (when a key
 * went onto a record): with no entry, a peer's older K| detach wins and takes the
 * key away again. Returns 0, or -1 on error. */
static int kfile_replace(const ais *a, const char *file, long id,
                         const char *ts, const char *hash, const char *key)
{
    char path[AIS_PATH_MAX], tmp[AIS_PATH_MAX];
    char orig[AIS_LINE_MAX];
    char enc[AIS_KEY_MAX];
    FILE *in, *out;

    if (key == NULL || key_encode(key, enc, sizeof enc) != 0)
        return -1;
    if (compact_path(a, file, path, sizeof(path)) != 0)
        return -1;
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
        return -1;

    out = fopen(tmp, "w");
    if (out == NULL)
        return -1;

    in = fopen(path, "r");                   /* absent is fine: we are creating it */
    if (in != NULL) {
        while (store_side_gets(orig, sizeof(orig), in) != NULL) {
            const char *k = NULL;
            size_t klen = 0;
            if (kfile_peek(orig, &k, &klen) == id && k != NULL && kfile_is(k, klen, enc))
                continue;                    /* the entry being replaced */
            fputs(orig, out);
        }
        fclose(in);
    }
    key_encode_v1(key, enc, sizeof enc);
    fprintf(out, "%ld|%s|%s|%s\n", id, ts ? ts : "", hash ? hash : "", enc);
    if (store_side_close(out) != 0) {
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* One batch of older entries. ALT is the spellings the record's line has of the same
 * key, each as that release filed it. */
#define REFOLD_BATCH 64
struct refold {
    int n, left;
    struct {
        long id;
        int seen, off;
        char ts[AIS_TS_MAX], hash[17], key[AIS_KEY_NAME_MAX + 1], alt[2 * AIS_KEY_NAME_MAX + 2];
    } e[REFOLD_BATCH];
};

/* The next of the space-separated keys at *P into TOK, 0 when there is none left. One
 * too long to be filed is passed over. */
static int next_key(const char **p, char tok[AIS_KEY_MAX])
{
    size_t n;

    do {
        *p += strspn(*p, " \t");
        n = strcspn(*p, " \t");
        if (n > 0 && n <= AIS_KEY_NAME_MAX)
            memcpy(tok, *p, n);
        *p += n;
    } while (n > AIS_KEY_NAME_MAX);
    tok[n] = '\0';
    return n > 0;
}

static int refold_seek(long id, const char *ts, const char *keys, const char *value, void *vp)
{
    struct refold *r = vp;
    char tok[AIS_KEY_MAX], v1[AIS_KEY_MAX], enc[AIS_KEY_MAX];
    int i;

    (void)ts; (void)value;
    for (i = 0; i < r->n; i++) {
        const char *p = keys;
        char *alt = r->e[i].alt;
        size_t left = sizeof r->e[i].alt;
        if (r->e[i].id != id || r->e[i].seen)
            continue;                        /* the first line carries the keys */
        r->e[i].seen = 1;
        r->left--;
        while (next_key(&p, tok))
            if (key_encode(tok, enc, sizeof enc) == 0 &&
                kfile_is(r->e[i].key, strlen(r->e[i].key), enc) &&
                key_encode_v1(tok, v1, sizeof v1) == 0 && strlen(v1) + 1 < left) {
                int n = snprintf(alt, left, "%s ", v1);
                alt += n;
                left -= (size_t)n;
            }
    }
    return (r->left == 0) ? -2 : 0;          /* nothing left to look for; -1 is an error */
}

/* One ktomb entry against the batch: which spellings it takes off. */
static void refold_named(struct refold *r, const char *line)
{
    char tok[AIS_KEY_MAX], enc[AIS_KEY_MAX];
    const char *k, *p;
    size_t n;
    long id = kfile_peek(line, &k, &n);
    int i;

    for (i = 0; i < r->n; i++) {
        if (r->e[i].id != id)
            continue;
        if (line[0] == '0' && key_encode(r->e[i].key, enc, sizeof enc) == 0 && kfile_is(k, n, enc))
            r->e[i].off = 1;
        for (p = r->e[i].alt; next_key(&p, tok); )
            if (strlen(tok) == n && memcmp(k, tok, n) == 0)
                memset(r->e[i].alt + (p - r->e[i].alt) - n, ' ', n);
    }
}

/* Settle the entries of ktomb an older release wrote. One goes when its record still
 * has the key in a spelling no entry names: they are one key now, and it is on. The
 * others take the 0 (kfile_older). The posting is made to agree where it may not: ON,
 * since on a disk that ignores case the two spellings shared one, and OFF in a tree
 * filed under one key before that release wrote the entry. The records are found a
 * batch at a time, as ais_merge_attach_many does: an edit of the tags leaves no "off"
 * to seek by. */
static int ktomb_refold(ais *a, int on_too, int off_too)
{
    char path[AIS_PATH_MAX], tmp[AIS_PATH_MAX], line[AIS_LINE_MAX], tok[AIS_KEY_MAX];
    struct refold r;
    FILE *in, *out, *again;
    int more = 1, i, rc = 0;

    if (compact_path(a, "ktomb", path, sizeof(path)) != 0 ||
        snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
        return -1;
    in = fopen(path, "r");
    if (in == NULL)
        return (errno == ENOENT) ? 0 : -1;
    out = fopen(tmp, "w");
    if (out == NULL) {
        fclose(in);
        return -1;
    }
    while (more && rc == 0) {
        r.n = 0;
        while (r.n < REFOLD_BATCH && (more = store_side_gets(line, sizeof(line), in) != NULL)) {
            const char *ts, *h, *k;
            if (!kfile_older(line)) {
                fputs(line, out);
                continue;
            }
            r.e[r.n].id = kfile_parse(line, &ts, &h, &k);
            r.e[r.n].seen = r.e[r.n].off = 0;
            r.e[r.n].alt[0] = '\0';
            snprintf(r.e[r.n].ts, sizeof r.e[0].ts, "%s", ts);
            snprintf(r.e[r.n].hash, sizeof r.e[0].hash, "%s", h);
            snprintf(r.e[r.n].key, sizeof r.e[0].key, "%s", k);
            r.n++;
        }
        r.left = r.n;
        if (r.n > 0) {
            if (store_each_record(a, refold_seek, &r) == -1 || (again = fopen(path, "r")) == NULL)
                rc = -1;
            else {
                while (store_side_gets(line, sizeof(line), again) != NULL)
                    refold_named(&r, line);
                fclose(again);
            }
        }
        for (i = 0; i < r.n && rc == 0; i++) {
            const char *p = r.e[i].alt;
            int on = !r.e[i].off && next_key(&p, tok);

            if (!on)
                fprintf(out, "0%ld|%s|%s|%s\n", r.e[i].id, r.e[i].ts, r.e[i].hash, r.e[i].key);
            if (on && on_too)
                rc = post_insert(a, r.e[i].key, r.e[i].id);
            if (!on && off_too)
                rc = post_remove(a, r.e[i].key, r.e[i].id);
        }
    }
    fclose(in);
    if (store_side_close(out) != 0 || rc != 0 || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* Has ktomb an entry of an older release? 1, 0, -1. */
static int ktomb_older(const ais *a)
{
    char path[AIS_PATH_MAX], line[AIS_LINE_MAX];
    FILE *fp;
    int found = 0;

    if (compact_path(a, "ktomb", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "r");
    if (fp == NULL)
        return (errno == ENOENT) ? 0 : -1;
    while (!found && store_side_gets(line, sizeof(line), fp) != NULL)
        found = kfile_older(line);
    fclose(fp);
    return found;
}

static int kfile_active(const ais *a, const char *file)
{
    char path[AIS_PATH_MAX];
    struct stat st;

    if (compact_path(a, file, path, sizeof(path)) != 0)
        return -1;
    if (stat(path, &st) != 0)
        return (errno == ENOENT) ? 0 : -1;
    return st.st_size > 0;
}

/* The two key-level files, same shape, opposite sign: ktomb says a key was taken
 * OFF a record, katt says it was put ON one. Both are (id, ts, record hash, key)
 * and share every accessor above, differing only in how they are written -- ktomb
 * is an append-only log of removals, katt one entry per pair (the time it was last
 * attached), so katt_set replaces rather than appends. */
int ktomb_append(const ais *a, long id, const char *ts, const char *hash, const char *key)
{ return kfile_append(a, "ktomb", id, ts, hash, key, 1); }
int ktomb_each(const ais *a, ktomb_cb cb, void *ctx)  { return kfile_each(a, "ktomb", cb, ctx); }
int ktomb_contains(const ais *a, long id, const char *key)
{ return kfile_contains(a, "ktomb", id, key); }
int ktomb_lookup(const ais *a, long id, const char *key, char *ts, size_t tsz)
{ return kfile_lookup(a, "ktomb", id, key, ts, tsz); }
int ktomb_remove(const ais *a, long id, const char *key)
{ return kfile_remove(a, "ktomb", id, key); }
int ktomb_active(const ais *a)                        { return kfile_active(a, "ktomb"); }
int ktomb_rehash(const ais *a, long id, const char *hash)
{ return kfile_rehash(a, "ktomb", id, hash); }

int katt_set(const ais *a, long id, const char *ts, const char *hash, const char *key)
{
    /* One entry per pair (when, not a log), written as one atomic rewrite; see
     * kfile_replace. */
    return kfile_replace(a, "katt", id, ts, hash, key);
}

int katt_add(const ais *a, long id, const char *ts, const char *hash, const char *key)
{ return kfile_append(a, "katt", id, ts, hash, key, 0); }
int katt_lookup(const ais *a, long id, const char *key, char *ts, size_t tsz)
{ return kfile_lookup(a, "katt", id, key, ts, tsz); }
int katt_each(const ais *a, ktomb_cb cb, void *ctx)   { return kfile_each(a, "katt", cb, ctx); }
int katt_forget(const ais *a, long id, const char *key)
{ return kfile_remove(a, "katt", id, key); }
int katt_active(const ais *a)                         { return kfile_active(a, "katt"); }
int katt_rehash(const ais *a, long id, const char *hash)
{ return kfile_rehash(a, "katt", id, hash); }

int edits_append(const ais *a, const char *ts, const char *hash, const char *value)
{
    char path[AIS_PATH_MAX];
    FILE *fp;

    if (compact_path(a, "edits", path, sizeof(path)) != 0)
        return -1;
    fp = store_side_append(path);
    if (fp == NULL)
        return -1;
    fprintf(fp, "%s|%s|%s\n", ts, hash, value);
    if (store_side_close(fp) != 0)
        return -1;
    return 0;
}

int edits_each(const ais *a, edits_cb cb, void *ctx)
{
    char path[AIS_PATH_MAX], line[AIS_LINE_MAX];
    FILE *fp;
    int rc = 0;

    if (compact_path(a, "edits", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "r");
    if (fp == NULL)
        return (errno == ENOENT) ? 0 : -1;
    while (store_side_gets(line, sizeof line, fp) != NULL) {
        char *h, *v, *nl;
        nl = strchr(line, '\n');
        if (nl != NULL) *nl = '\0';
        h = strchr(line, '|');
        if (h == NULL) continue;
        *h++ = '\0';
        v = strchr(h, '|');
        if (v == NULL) continue;
        *v++ = '\0';
        if (cb(line, h, v, ctx) != 0) { rc = 1; break; }
    }
    fclose(fp);
    return rc;
}

/* --forget-deleted and the edit log. Dropping the log whole was tried: an edit
 * the compacting device had not yet synced then reverted, and the pre-edit text
 * settled on every device as a second record. A fact is a trace of old text too,
 * so each fact whose chain ends in a live value is rewritten to name that value
 * directly (the intermediate texts are forgotten), and a fact whose chain ends
 * in a deleted or absent value is dropped with the tombstones. */
struct edits_purge_ctx { const ais *a; struct edits_mem *m; FILE *out; int err; };

static int edits_purge_cb(const char *ts, const char *hash, const char *value, void *vp)
{
    struct edits_purge_ctx *P = vp;
    char fin[AIS_LINE_MAX];
    long id = 0;
    const char *keep = value;

    if (edits_mem_lookup(P->m, hash, "", fin, sizeof fin) == 1)
        keep = fin;                          /* the chain's end, from this fact's hash */
    if (store_find_value(P->a, keep, &id) != 1 || tomb_contains(P->a, id) != 0)
        return 0;                            /* ends deleted or absent: forgotten */
    {   /* a cycle (v1 -> v2 -> v1) collapses to an identity fact: a copy of the
         * start text is already current, so there is nothing to translate */
        char endh[17];
        content_hash(keep, endh);
        if (strcmp(endh, hash) == 0)
            return 0;
    }
    if (fprintf(P->out, "%s|%s|%s\n", ts, hash, keep) < 0)
        P->err = 1;
    return P->err;
}

int edits_purge(const ais *a)
{
    char path[AIS_PATH_MAX], newp[AIS_PATH_MAX];
    struct edits_mem m;
    struct edits_purge_ctx P;

    if (edits_active(a) <= 0)
        return edits_active(a) < 0 ? -1 : 0;
    if (compact_path(a, "edits", path, sizeof(path)) != 0 ||
        snprintf(newp, sizeof newp, "%s.new", path) >= (int)sizeof newp)
        return -1;
    if (edits_mem_load(a, &m) != 0)
        return -1;
    P.a = a;
    P.m = &m;
    P.err = 0;
    P.out = fopen(newp, "w");
    if (P.out == NULL) { edits_mem_free(&m); return -1; }
    {
        int ok = (edits_each(a, edits_purge_cb, &P) >= 0 && !P.err);
        if (store_side_close(P.out) != 0)
            ok = 0;
        edits_mem_free(&m);
        if (!ok || rename(newp, path) != 0) { remove(newp); return -1; }
    }
    return 0;
}


int edits_active(const ais *a)
{
    char path[AIS_PATH_MAX];
    struct stat st;

    if (compact_path(a, "edits", path, sizeof(path)) != 0)
        return -1;
    if (stat(path, &st) != 0)
        return (errno == ENOENT) ? 0 : -1;
    return st.st_size > 0;
}

struct edits_known_ctx { const char *hash, *ts; int known; };

static int edits_known_cb(const char *ts, const char *hash, const char *value, void *vp)
{
    struct edits_known_ctx *K = vp;
    (void)value;
    if (strcmp(hash, K->hash) == 0 && strcmp(ts, K->ts) >= 0) {
        K->known = 1;
        return 1;
    }
    return 0;
}

int edits_known(const ais *a, const char *hash, const char *ts)
{
    struct edits_known_ctx K;
    K.hash = hash; K.ts = ts; K.known = 0;
    if (edits_each(a, edits_known_cb, &K) < 0)
        return -1;
    return K.known;
}

/* Facts are followed in the order they were recorded, which on any one device is
 * the order the edits happened (its own, and the ones it applied as they
 * arrived), and a fact's clock never goes backwards along that walk: so a chain
 * X -> Y -> Z ends at Z, and a same-second cycle X -> Y -> X ends where the file
 * says it ended. A further pass from the top, for a chain recorded out of order,
 * accepts only facts strictly later than the last one taken, which is what
 * keeps a cycle from spinning. One algorithm, over the loaded log; edits_lookup
 * wraps it for a one-shot caller. */

static unsigned long long hash_hex(const char *h)
{
    char *end;
    unsigned long long v;
    if (strlen(h) != 16)
        return 0;
    v = strtoull(h, &end, 16);
    return (end == h + 16) ? v : 0;
}

int edits_mem_load(const ais *a, struct edits_mem *m)
{
    char path[AIS_PATH_MAX];
    FILE *fp;
    long sz;
    char *p;
    int cap = 0, i;

    memset(m, 0, sizeof *m);
    if (compact_path(a, "edits", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "r");
    if (fp == NULL)
        return (errno == ENOENT) ? 0 : -1;
    if (fseek(fp, 0, SEEK_END) != 0 || (sz = ftell(fp)) < 0 ||
        fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return -1; }
    m->buf = malloc((size_t)sz + 1);
    if (m->buf == NULL) { fclose(fp); return -1; }
    if (fread(m->buf, 1, (size_t)sz, fp) != (size_t)sz) {
        fclose(fp); free(m->buf); m->buf = NULL; return -1;
    }
    fclose(fp);
    m->buf[sz] = '\0';

    for (p = m->buf; p < m->buf + sz; ) {
        char *line = p, *nl, *h, *v;
        nl = memchr(p, '\n', (size_t)(m->buf + sz - p));
        if (nl == NULL)
            break;                           /* cut short: store_side_gets' rule */
        *nl = '\0';
        p = nl + 1;
        if (strlen(line) != (size_t)(nl - line))
            continue;                        /* a zero byte: damaged */
        h = strchr(line, '|');
        if (h == NULL) continue;
        *h++ = '\0';
        v = strchr(h, '|');
        if (v == NULL) continue;
        *v++ = '\0';
        if (m->n == cap) {
            void *nts, *nval, *nh;
            cap = cap ? cap * 2 : 256;
            nts  = realloc(m->ts,  (size_t)cap * sizeof *m->ts);
            nval = realloc(m->val, (size_t)cap * sizeof *m->val);
            nh   = realloc(m->h,   (size_t)cap * sizeof *m->h);
            if (nts  != NULL) m->ts  = nts;
            if (nval != NULL) m->val = nval;
            if (nh   != NULL) m->h   = nh;
            if (nts == NULL || nval == NULL || nh == NULL) {
                edits_mem_free(m);
                return -1;
            }
        }
        m->ts[m->n]  = line;
        m->val[m->n] = v;
        m->h[m->n]   = hash_hex(h);
        m->n++;
    }

    if (m->n > 0) {
        unsigned tsize = 16;
        while (tsize < (unsigned)m->n * 2u)
            tsize *= 2;
        m->tab  = malloc(tsize * sizeof *m->tab);
        m->next = malloc((size_t)m->n * sizeof *m->next);
        if (m->tab == NULL || m->next == NULL) { edits_mem_free(m); return -1; }
        m->mask = tsize - 1;
        for (i = 0; i < (int)tsize; i++)
            m->tab[i] = -1;
        for (i = m->n - 1; i >= 0; i--) {       /* push-front backwards: chains ascend */
            unsigned b = (unsigned)m->h[i] & m->mask;
            m->next[i] = m->tab[b];
            m->tab[b] = i;
        }
    }
    return 0;
}

void edits_mem_free(struct edits_mem *m)
{
    free(m->buf); free(m->ts); free(m->val); free(m->h);
    free(m->next); free(m->tab);
    memset(m, 0, sizeof *m);
}

int edits_mem_lookup(const struct edits_mem *m, const char *hash,
                     const char *line_ts, char *out, size_t outsz)
{
    char last[AIS_TS_MAX];
    unsigned long long want;
    int pass, found = 0;

    if (m->n == 0)
        return 0;
    want = hash_hex(hash);
    if (want == 0 && strcmp(hash, "0000000000000000") != 0)
        return 0;
    last[0] = '\0';
    for (pass = 0; pass < 32; pass++) {
        int progress = 0, pos = -1;
        for (;;) {
            int i, j = -1;
            for (i = m->tab[(unsigned)want & m->mask]; i != -1; i = m->next[i]) {
                int cmp;
                if (i <= pos || m->h[i] != want)
                    continue;
                if (strcmp(m->ts[i], line_ts) <= 0)
                    continue;                /* not newer than the copy */
                cmp = strcmp(m->ts[i], last);
                if (pass == 0 ? cmp < 0 : cmp <= 0)
                    continue;                /* the clock does not go back */
                j = i;                       /* chains ascend: first hit = file order */
                break;
            }
            if (j < 0)
                break;
            snprintf(out, outsz, "%s", m->val[j]);
            {
                char hh[17];
                content_hash(out, hh);
                want = hash_hex(hh);
            }
            snprintf(last, sizeof last, "%s", m->ts[j]);
            pos = j;
            progress = 1;
            found = 1;
        }
        if (!progress)
            break;
    }
    return found;
}

int edits_lookup(const ais *a, const char *hash, const char *line_ts, char *out, size_t outsz)
{
    struct edits_mem m;
    int rc;

    if (edits_mem_load(a, &m) != 0)
        return -1;
    rc = edits_mem_lookup(&m, hash, line_ts, out, outsz);
    edits_mem_free(&m);
    return rc;
}

/* tomb_active: 1 if anything is deleted at all, 0 if the tomb is empty/absent, -1
 * on error. A cheap stat, so read paths can skip per-id liveness checks entirely
 * on the common index where nothing has ever been deleted. */
/* MTS -- when each record was last edited HERE, one fixed-width slot per id.
 *
 * Merging compares a peer's delete against the record's timestamp, which is its
 * creation time, so without this an edit made AFTER a remote delete loses to it:
 * a tag added two seconds after another device deleted the record is thrown away
 * with it. A later user action must beat an earlier delete, and an edit is one.
 *
 * The store line's ts is left alone. The exported A| line carries ONE timestamp
 * for the record and its whole key set, and the import hands that same timestamp
 * to attach_wins, so raising it would outrank KEY deletes too: a device that
 * removed a tag would see it come back the moment any other device touched the
 * record, erasing the ktomb that proves the removal. The edit clock stays LOCAL,
 * and only a record that actually survives a delete is restamped (ais_merge_del),
 * which is how the decision reaches the other devices at all.
 *
 * Shape: slot k = id k, MTS_TS_LEN (20) chars plus a newline, blank = never edited,
 * exactly like the "off" accelerator. Fixed width buys an O(1) seek in and out,
 * no parsing, no allocation on the record path, and a file bounded by the highest
 * id rather than by the number of edits ever made.
 *
 * One-second timestamps mean an edit and a delete inside the SAME second resolve
 * to the delete (ties are sticky, MERGE.md). */
/* A canonical timestamp is exactly "YYYY-MM-DDThh:mm:ssZ". AIS_TS_MAX is the
 * BUFFER size (with slack), not the string length, so the slot is sized from the
 * string: a slot wider than the data would misalign every later entry. */
#define MTS_TS_LEN 20
#define MTS_W (MTS_TS_LEN + 1)      /* the timestamp plus '\n' */

static int slot_set(const ais *a, const char *file, long id, const char *ts)
{
    char path[AIS_PATH_MAX], slot[MTS_W + 1];
    FILE *f;
    long want;

    if (id <= 0 || ts == NULL || (int)strlen(ts) != MTS_TS_LEN)
        return -1;
    if (compact_path(a, file, path, sizeof path) != 0)
        return -1;
    f = fopen(path, "r+");
    if (f == NULL) {
        f = fopen(path, "w");            /* first one in this index */
        if (f == NULL)
            return -1;
    }
    /* Seeking past the end leaves a hole that reads back as NUL, not as the blank
     * slot readers expect, so pad explicitly -- and pad from a slot BOUNDARY.
     * These files are pure position (slot k IS id k+1), so a length that is not a
     * whole number of slots shifts every later id by the remainder, each then
     * reading another record's timestamp. slot_get refuses a misaligned file, but
     * padding from a ragged end would carry the misalignment forward for good
     * instead of squaring it up. A partial trailing slot can only be a torn write,
     * and it describes at most one id. */
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    {
        long end = ftell(f);
        if (end < 0) { fclose(f); return -1; }
        if (end % (long)MTS_W != 0) {
            long aligned = end - (end % (long)MTS_W);
            if (fflush(f) != 0 || ftruncate(fileno(f), aligned) != 0 ||
                fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
        }
    }
    want = (id - 1) * (long)MTS_W;
    while (ftell(f) < want) {
        memset(slot, ' ', MTS_W - 1);
        slot[MTS_W - 1] = '\n';
        if (fwrite(slot, 1, MTS_W, f) != MTS_W) { fclose(f); return -1; }
    }
    if (fseek(f, want, SEEK_SET) != 0) { fclose(f); return -1; }
    snprintf(slot, sizeof slot, "%s\n", ts);
    if (fwrite(slot, 1, MTS_W, f) != MTS_W) { fclose(f); return -1; }
    return (fclose(f) == 0) ? 0 : -1;
}

/* Forget an id's edit time. Called when the record dies: delete is delete, and a
 * timestamp recording when the user last touched something they removed is exactly
 * the residue the index promises not to keep. */
static int slot_clear(const ais *a, const char *file, long id)
{
    char path[AIS_PATH_MAX], slot[MTS_W];
    FILE *f;
    int rc;

    if (id <= 0)
        return 0;
    if (compact_path(a, file, path, sizeof path) != 0)
        return -1;
    f = fopen(path, "r+");
    if (f == NULL)
        return (errno == ENOENT) ? 0 : -1;
    /* Nothing to clear beyond the end: the slot is already absent, and writing
     * there would extend the file with a hole (for a high id, id * MTS_W of mostly
     * nothing) to record what the absence already says. */
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
    if (ftell(f) <= (id - 1) * (long)MTS_W) { fclose(f); return 0; }
    if (fseek(f, (id - 1) * (long)MTS_W, SEEK_SET) != 0) { fclose(f); return 0; }
    memset(slot, ' ', MTS_W - 1);
    slot[MTS_W - 1] = '\n';
    rc = (fwrite(slot, 1, MTS_W, f) == MTS_W) ? 0 : -1;
    return (fclose(f) == 0) ? rc : -1;
}

static int slot_get(const ais *a, const char *file, long id, char *out, size_t outsz)
{
    char path[AIS_PATH_MAX], slot[MTS_W + 1];
    FILE *f;

    if (outsz > 0)
        out[0] = '\0';
    if (id <= 0)
        return 0;
    if (compact_path(a, file, path, sizeof path) != 0)
        return -1;
    f = fopen(path, "r");
    if (f == NULL)
        return (errno == ENOENT) ? 0 : -1;
    if (fseek(f, (id - 1) * (long)MTS_W, SEEK_SET) != 0) { fclose(f); return 0; }
    if (fread(slot, 1, MTS_W, f) != MTS_W) { fclose(f); return 0; }   /* beyond the file, or cut short */
    fclose(f);
    if (slot[0] == ' ' || slot[0] == '\0')
        return 0;                                                     /* never edited */
    if (slot[MTS_W - 1] != '\n')
        return 0;                                                     /* not a whole slot */
    slot[MTS_W - 1] = '\0';
    /* Validate before anyone can act on it: unlike "off", whose worst failure is a
     * fallback scan, this value can be written into a store line by the restamp,
     * where a stray '|' or newline would split the record and lose its value. A
     * damaged slot must read as "never edited". */
    if (!store_looks_like_ts(slot) || strlen(slot) != MTS_TS_LEN ||
        strpbrk(slot, "|\r\n") != NULL)
        return 0;
    snprintf(out, outsz, "%s", slot);
    return 1;
}

/* MTS: when the user last touched the record here. STS: the time this record was
 * restamped to after SURVIVING a peer's delete -- exported so the peer converges,
 * but deliberately kept OUT of the store line. In the line it makes the outcome
 * depend on the order the import reads peer bundles in: a K| detach arriving after
 * the delete in the same pass compares against the raised time and loses, one
 * arriving before it compares against the creation time and wins, and which you
 * get is readdir order. The line keeps its own meaning; only the export is raised. */
static int slot_forget_dead(const ais *a, const char *file);

int mts_set(const ais *a, long id, const char *ts)   { return slot_set(a, "mts", id, ts); }
int mts_clear(const ais *a, long id)                 { return slot_clear(a, "mts", id); }
int mts_get(const ais *a, long id, char *o, size_t n){ return slot_get(a, "mts", id, o, n); }
/* Does this index hold ANY survival at all? A cheap stat, so the export can skip
 * the per-record seek on the overwhelmingly common index that has none. */
int sts_active(const ais *a)
{
    char path[AIS_PATH_MAX];
    struct stat st;

    if (compact_path(a, "sts", path, sizeof path) != 0)
        return -1;
    if (stat(path, &st) != 0)
        return (errno == ENOENT) ? 0 : -1;
    return (st.st_size > 0) ? 1 : 0;
}

int sts_set(const ais *a, long id, const char *ts)   { return slot_set(a, "sts", id, ts); }
int sts_clear(const ais *a, long id)                 { return slot_clear(a, "sts", id); }
int sts_get(const ais *a, long id, char *o, size_t n){ return slot_get(a, "sts", id, o, n); }

int mts_forget_dead(const ais *a)
{
    int rc = slot_forget_dead(a, "mts");
    return (slot_forget_dead(a, "sts") != 0) ? -1 : rc;
}

/* The timestamp an EXPORT should carry: the later of the line's own time and any
 * delete this record has survived. */
void sts_effective(const ais *a, long id, const char *line_ts, char *out, size_t outsz)
{
    char sv[AIS_TS_MAX];

    snprintf(out, outsz, "%s", line_ts != NULL ? line_ts : "");
    if (sts_get(a, id, sv, sizeof sv) == 1 && sv[0] != '\0' && strcmp(sv, out) > 0)
        snprintf(out, outsz, "%s", sv);
}

/* The timestamp a DELETE is judged against: the latest of the record's creation
 * time, its last local edit, and any delete it has already survived. The last
 * matters as much as the first two: a record that came back because a peer's copy
 * outranked a tombstone still carries its creation time in the line, so without
 * folding `sts` in, the same D| relayed round the mesh deletes it again and the
 * record ping-pongs forever. */
void mts_effective(const ais *a, long id, const char *add_ts, char *out, size_t outsz)
{
    char t[AIS_TS_MAX];

    snprintf(out, outsz, "%s", add_ts != NULL ? add_ts : "");
    if (mts_get(a, id, t, sizeof t) == 1 && t[0] != '\0' && strcmp(t, out) > 0)
        snprintf(out, outsz, "%s", t);
    if (sts_get(a, id, t, sizeof t) == 1 && t[0] != '\0' && strcmp(t, out) > 0)
        snprintf(out, outsz, "%s", t);
}

/* Compaction drops the deleted records; their edit times go with them. One pass
 * over fixed-width slots, no allocation -- the record path stays stack-and-stream
 * (STYLE.md). A purged tombstone keeps its id, so its slot is cleared too. */
static int slot_forget_dead(const ais *a, const char *file)
{
    char path[AIS_PATH_MAX], slot[MTS_W];
    FILE *f;
    long id = 1;
    int rc = 0;

    if (compact_path(a, file, path, sizeof path) != 0)
        return -1;
    f = fopen(path, "r+");
    if (f == NULL)
        return (errno == ENOENT) ? 0 : -1;
    for (; ; id++) {
        if (fseek(f, (id - 1) * (long)MTS_W, SEEK_SET) != 0) break;
        if (fread(slot, 1, MTS_W, f) != MTS_W) break;        /* end of the file */
        if (slot[0] == ' ' || slot[0] == '\0')
            continue;                                        /* already blank */
        if (tomb_contains(a, id) != 1)
            continue;   /* live -- or unreadable, which must not read as "blank it" */
        memset(slot, ' ', MTS_W - 1);
        slot[MTS_W - 1] = '\n';
        if (fseek(f, (id - 1) * (long)MTS_W, SEEK_SET) != 0 ||
            fwrite(slot, 1, MTS_W, f) != MTS_W) { rc = -1; break; }
    }
    if (store_side_close(f) != 0)
        rc = -1;
    return rc;
}

int tomb_active(const ais *a)
{
    char path[AIS_PATH_MAX];
    struct stat st;

    if (compact_path(a, "tomb", path, sizeof(path)) != 0)
        return -1;
    if (stat(path, &st) != 0)
        return (errno == ENOENT) ? 0 : -1;
    return st.st_size > 0;
}


/* Recursively remove a directory tree. Returns 0, or -1 on error. Bounded by
 * the index's directory depth (idx/<p>/<key>), not by data size. */
static int compact_rmtree(const char *path)
{
    DIR *d;
    struct dirent *e;
    struct stat st;
    char child[AIS_PATH_MAX];
    int rc = 0;

    if (lstat(path, &st) != 0)
        return (errno == ENOENT) ? 0 : -1;
    if (!S_ISDIR(st.st_mode))
        return (unlink(path) == 0) ? 0 : -1;

    d = opendir(path);
    if (d == NULL)
        return -1;
    while ((e = readdir(d)) != NULL) {
        int n;
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        n = snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
        if (n < 0 || (size_t)n >= sizeof(child)) {
            rc = -1;
            break;
        }
        if (compact_rmtree(child) != 0) {
            rc = -1;
            break;
        }
    }
    closedir(d);
    if (rc == 0 && rmdir(path) != 0)
        rc = -1;
    return rc;
}

/* Streaming pass state: the open store.new and the handle (for posting writes
 * and tomb lookups). */
struct compact_ctx {
    ais  *a;
    FILE *out;
    FILE *off_out;     /* rebuilding "off": first-line offset per id          */
    FILE *multi_out;   /* rebuilding "multi": ids that carry >1 line          */
    long  maxid;       /* highest KEPT id seen; first-appearance test + next_id */
    long  maxseen;     /* highest id seen at all: a record's first line, kept or
                        * dropped, is the one whose id exceeds it (ids are
                        * issued in order; a continuation repeats its id)    */
    long  kept, dropped; /* records, counted once each, for the caller         */
    long  last_off_id; /* highest id written to "off" (drives gap sentinels)  */
    int   filter;      /* 1 if ktomb has entries: strip detached keys         */
    int   error;
};

/* Is a key of the LEN bytes at KEYS, space-separated, the same one as TOK? */
static int compact_has_key(const char *keys, size_t len, const char *tok)
{
    char one[AIS_KEY_MAX], have[AIS_KEY_MAX], want[AIS_KEY_MAX];
    const char *end = keys + len;
    size_t n;

    if (key_encode(tok, want, sizeof want) != 0)
        return 0;
    for (; keys < end; keys += n + 1) {
        n = strcspn(keys, " ");
        if (n < sizeof one) {
            memcpy(one, keys, n);
            one[n] = '\0';
            if (key_encode(one, have, sizeof have) == 0 && strcmp(have, want) == 0)
                return 1;
        }
    }
    return 0;
}

/* Write KEYS into OUT minus any key detached from ID (per ktomb, when FILTER) and
 * any second spelling of one already written, which only a key outside ASCII has
 * (releases up to 0.3.48): a posting takes an id once. Tokens
 * are space-separated, order preserved. Returns 0, or -1 on error / overflow. */
static int compact_visible_keys(const ais *a, long id, const char *keys, int filter,
                                char *out, size_t outsz)
{
    char buf[AIS_LINE_MAX];
    char *tok, *save;
    size_t used = 0;
    int n;

    n = snprintf(buf, sizeof(buf), "%s", keys);
    if (n < 0 || (size_t)n >= sizeof(buf))
        return -1;
    out[0] = '\0';
    for (tok = strtok_r(buf, " \t", &save); tok != NULL;
         tok = strtok_r(NULL, " \t", &save)) {
        int t = filter ? ktomb_contains(a, id, tok) : 0;
        if (t < 0)
            return -1;
        if (t == 1 || (key_beyond_ascii(tok) && compact_has_key(out, used, tok)))
            continue;                /* detached, or there already: strip permanently */
        n = snprintf(out + used, outsz - used, "%s%s", used ? " " : "", tok);
        if (n < 0 || used + (size_t)n >= outsz)
            return -1;
        used += (size_t)n;
    }
    return 0;
}

/* Copy one surviving store line into store.new and re-post its keys. The line's
 * original timestamp is carried through unchanged (compaction preserves when a
 * record was saved); a legacy line with no ts stays legacy. */
static int compact_line(long id, const char *ts, const char *keys,
                        const char *value, void *vp)
{
    struct compact_ctx *c = vp;
    int t = tomb_contains(c->a, id);
    char keysbuf[AIS_LINE_MAX];
    char fkeys[AIS_LINE_MAX];
    char *tok, *save;
    long offset;
    int n;

    if (t < 0) {
        c->error = 1;
        return -1;
    }
    if (id > c->maxseen) {
        c->maxseen = id;
        if (t == 1) c->dropped++; else c->kept++;
    }
    if (t == 1) {
        /* Dropped: this line was the last thing pointing at any blob it holds,
         * so the file goes with it. Deletes made before ais_doc_discard existed
         * left theirs behind, and until a peer stops seeing them they keep
         * riding every export (feed.c streams the whole blobs/ directory). */
        ais_doc_discard(c->a->dir, value);
        return 0;
    }

    if (compact_visible_keys(c->a, id, keys, c->filter, fkeys, sizeof(fkeys)) != 0) {
        c->error = 1;
        return -1;
    }

    offset = ftell(c->out);                  /* this line's offset in store.new */
    if (ts != NULL && ts[0] != '\0')
        fprintf(c->out, "%ld|%s|%s|%s\n", id, ts, fkeys, value);
    else
        fprintf(c->out, "%ld|%s|%s\n", id, fkeys, value);

    /* Re-index keys once per record, on its FIRST appearance: records are first
     * written in id order, so a record's first line is the one whose id exceeds
     * every id seen so far, and its add-continuation lines repeat an already-seen
     * id. Keeps posting files ascending and free of duplicate ids. */
    if (id <= c->maxid) {
        fprintf(c->multi_out, "%ld\n", id);  /* a continuation: id is multi-line */
        return 0;
    }
    /* first appearance: sentinel-fill the gap left by any dropped ids, then
     * record this id's first-line offset so "off" stays indexed by id. */
    while (c->last_off_id + 1 < id) {
        off_write(c->off_out, -1);
        c->last_off_id++;
    }
    off_write(c->off_out, offset);
    c->last_off_id = id;
    c->maxid = id;

    n = snprintf(keysbuf, sizeof(keysbuf), "%s", fkeys);
    if (n < 0 || (size_t)n >= sizeof(keysbuf)) {
        c->error = 1;
        return -1;
    }
    for (tok = strtok_r(keysbuf, " \t", &save); tok != NULL;
         tok = strtok_r(NULL, " \t", &save)) {
        /* A key too long to be a filename is skipped, not fatal. Writes refuse
         * one now, but an index written before they did already holds such a
         * line, and failing here made every later compaction fail too: the one
         * operation that rebuilds idx/ could never run again. The record keeps
         * its other keys and stays recallable under them. */
        if (strlen(tok) > AIS_KEY_NAME_MAX) {
            fprintf(stderr, "ais: warning: record %ld has a key of %lu bytes, past the "
                            "%d-byte limit;\n     it is not filed under that key\n",
                    id, (unsigned long)strlen(tok), AIS_KEY_NAME_MAX);
            continue;
        }
        if (post_append(c->a, tok, id) != 0) {
            c->error = 1;
            return -1;
        }
    }
    return 0;
}

/* Folder-sync B3: compaction drops the deleted records' store lines but must NOT
 * drop their DELETE tombstones, or an offline peer re-feeds the record and it
 * resurrects mesh-wide. Rewrite tomb keeping only hash-bearing (exportable)
 * entries; their ids are vestigial, but the D|ts|hash export keeps the delete
 * propagating. Atomic (temp+rename). Returns 0, or -1.
 *
 * PURGE: keep the id so the record stays suppressed HERE, drop the hash so the
 * line is neither exportable (feed.c's exp_dead skips a hash-less entry) nor
 * testable against a guess -- a deletion made final on this device, at the
 * documented price that a peer not synced since can push those records back. */
static int tomb_keep_hashed_x(ais *a, int purge)
{
    char path[AIS_PATH_MAX], tmp[AIS_PATH_MAX], line[AIS_LINE_MAX], work[AIS_LINE_MAX];
    FILE *in, *out;

    if (compact_path(a, "tomb", path, sizeof path) != 0)
        return -1;
    in = fopen(path, "r");
    if (in == NULL)
        return (errno == ENOENT) ? 0 : -1;       /* no tomb: nothing to retain */
    if (snprintf(tmp, sizeof tmp, "%s.new", path) >= (int)sizeof tmp) { fclose(in); return -1; }
    out = fopen(tmp, "w");
    if (out == NULL) { fclose(in); return -1; }
    while (store_side_gets(line, sizeof line, in) != NULL) {
        char *t, *h, *nl;
        snprintf(work, sizeof work, "%s", line);
        nl = strchr(work, '\n'); if (nl != NULL) *nl = '\0';
        t = strchr(work, '|');
        h = NULL;
        if (t != NULL) { h = strchr(t + 1, '|'); if (h != NULL) h++; }
        if (h == NULL || h[0] == '\0')
            continue;                             /* v1, already local-only */
        if (purge) {
            *h = '\0';                            /* "id|ts|" -- suppresses, never travels */
            fprintf(out, "%s\n", work);
        } else {
            fputs(line, out);                     /* hash-bearing: retain verbatim */
        }
    }
    if (fclose(in) != 0) { fclose(out); remove(tmp); return -1; }
    if (store_side_close(out) != 0) { remove(tmp); return -1; }
    if (rename(tmp, path) != 0) { remove(tmp); return -1; }
    return 0;
}


/* Folder-sync I1: compaction strips detached keys from the store lines but must
 * NOT drop the KEY tombstones that carry a hash, or a peer still holding the key
 * re-attaches it. Rewrite ktomb keeping only the exportable hash-bearing
 * "id|ts|hash|key" entries; legacy hash-less "id|key" entries drop (pre-sync,
 * already stripped from the store above). Atomic. Returns 0, or -1. */
static int ktomb_keep_hashed_x(ais *a, int purge)
{
    char path[AIS_PATH_MAX], tmp[AIS_PATH_MAX], line[AIS_LINE_MAX], work[AIS_LINE_MAX];
    FILE *in, *out;

    if (compact_path(a, "ktomb", path, sizeof path) != 0)
        return -1;
    in = fopen(path, "r");
    if (in == NULL)
        return (errno == ENOENT) ? 0 : -1;
    if (snprintf(tmp, sizeof tmp, "%s.new", path) >= (int)sizeof tmp) { fclose(in); return -1; }
    out = fopen(tmp, "w");
    if (out == NULL) { fclose(in); return -1; }
    while (store_side_gets(line, sizeof line, in) != NULL) {
        const char *ts, *h, *k;
        snprintf(work, sizeof work, "%s", line);
        if (kfile_parse(work, &ts, &h, &k) < 0 || k == NULL || h[0] == '\0')
            continue;
        if (purge) {
            /* Blank the hash so the detach stops travelling and stops being
             * testable. The key stays: ktomb_contains needs (id,key) to keep
             * suppressing it here, and the key name is in idx/ and the store
             * anyway -- only the EXPORT carried it to other people. */
            fprintf(out, "%s|%s||%s\n", work, ts, k);
        } else {
            fputs(line, out);                /* hash-bearing: retain verbatim */
        }
    }
    if (fclose(in) != 0) { fclose(out); remove(tmp); return -1; }
    if (store_side_close(out) != 0) { remove(tmp); return -1; }
    if (rename(tmp, path) != 0) { remove(tmp); return -1; }
    return 0;
}

/* katt records WHEN a key was attached, so an entry is only worth keeping while
 * that is still true: drop the ones whose record is gone and the ones whose key
 * has since been detached, or the export would go on advertising an attach that
 * no longer exists. Atomic. Returns 0, or -1. */
static int katt_keep_attached(ais *a)
{
    char path[AIS_PATH_MAX], tmp[AIS_PATH_MAX], line[AIS_LINE_MAX], work[AIS_LINE_MAX];
    FILE *in, *out;
    long kept = 0;

    if (compact_path(a, "katt", path, sizeof path) != 0)
        return -1;
    in = fopen(path, "r");
    if (in == NULL)
        return (errno == ENOENT) ? 0 : -1;
    if (snprintf(tmp, sizeof tmp, "%s.new", path) >= (int)sizeof tmp) { fclose(in); return -1; }
    out = fopen(tmp, "w");
    if (out == NULL) { fclose(in); return -1; }
    while (store_side_gets(line, sizeof line, in) != NULL) {
        const char *ts, *h, *k;
        long id;
        snprintf(work, sizeof work, "%s", line);
        id = kfile_parse(work, &ts, &h, &k);
        if (id < 0 || k == NULL || h[0] == '\0')
            continue;
        if (tomb_contains(a, id) != 0 || ktomb_contains(a, id, k) != 0)
            continue;
        fputs(line, out);
        kept++;
    }
    if (fclose(in) != 0) { fclose(out); remove(tmp); return -1; }
    if (store_side_close(out) != 0) { remove(tmp); return -1; }
    if (kept == 0) { remove(tmp); return (unlink(path) != 0 && errno != ENOENT) ? -1 : 0; }
    if (rename(tmp, path) != 0) { remove(tmp); return -1; }
    return 0;
}

/* The empty file that says idx/ is filed as key_encode names a key now. */
static int fold_mark(const ais *a, int set)
{
    char mark[AIS_PATH_MAX];
    struct stat st;
    FILE *fp;

    if (compact_path(a, "idx/.fold", mark, sizeof(mark)) != 0)
        return -1;
    if (!set)
        return lstat(mark, &st) == 0;
    fp = fopen(mark, "w");
    return (fp != NULL) ? fclose(fp) : -1;
}

static int compact_locked(ais *a)
{
    char storepath[AIS_PATH_MAX];
    char newpath[AIS_PATH_MAX];
    char offp[AIS_PATH_MAX], offnew[AIS_PATH_MAX];
    char multip[AIS_PATH_MAX], multinew[AIS_PATH_MAX];
    char idxpath[AIS_PATH_MAX];
    char idxbak[AIS_PATH_MAX], idxgone[AIS_PATH_MAX];
    struct compact_ctx c;
    struct stat st;
    int staged = 0;                          /* 1 while the old idx sits in idx.bak */
    int rc = -1;

    /* another process may have saved since this handle read it */
    if (store_load_next_id(a) != 0)
        return -1;
    c.a = a;
    c.out = NULL;
    c.off_out = NULL;
    c.multi_out = NULL;
    c.maxid = 0;
    c.maxseen = 0;
    c.kept = 0;
    c.dropped = 0;
    c.last_off_id = 0;
    c.error = 0;
    c.filter = ktomb_active(a);              /* strip detached keys if any */
    if (c.filter < 0)
        return -1;

    if (compact_path(a, "store", storepath, sizeof(storepath)) != 0 ||
        compact_path(a, "store.new", newpath, sizeof(newpath)) != 0 ||
        compact_path(a, "idx", idxpath, sizeof(idxpath)) != 0 ||
        compact_path(a, "idx.bak", idxbak, sizeof(idxbak)) != 0 ||
        compact_path(a, "idx.gone", idxgone, sizeof(idxgone)) != 0)
        return -1;

    /* Stage the old posting tree aside instead of destroying it up front. get()
     * reads idx/ with NO store fallback, so a mid-stream error (ENOSPC, a failed
     * post_append) leaving idx/ half-built or empty would make every keyed lookup
     * silently return nothing. compact_line rebuilds a FRESH idx/ (post_append
     * appends, so it must start empty) while the working copy waits in idx.bak;
     * the cleanup path rolls it back on any failure before the store is
     * committed. */
    if (compact_rmtree(idxbak) != 0)         /* debris from a prior crashed run: this
                                              * pass rebuilds idx/ from the store, so a
                                              * stale backup only blocks the rename below */
        return -1;
    compact_rmtree(idxgone);                 /* best-effort: a tree a previous run was
                                              * deleting when it died (see the commit) */
    {   /* and any half-written arriving document a killed import left behind. The
         * name is a dotfile so it never travels (feed.c's export skips those); it
         * would otherwise sit in blobs/ forever, costing space and nothing else. */
        char blobsdir[AIS_PATH_MAX], victim[AIS_PATH_MAX];
        DIR *bd;
        struct dirent *be;
        if (snprintf(blobsdir, sizeof blobsdir, "%s/blobs", a->dir) < (int)sizeof blobsdir &&
            (bd = opendir(blobsdir)) != NULL) {
            while ((be = readdir(bd)) != NULL) {
                if (strncmp(be->d_name, ".incoming-", 10) != 0)
                    continue;
                if (snprintf(victim, sizeof victim, "%s/%s", blobsdir, be->d_name)
                        < (int)sizeof victim)
                    unlink(victim);
            }
            closedir(bd);
        }
    }
    if (lstat(idxpath, &st) == 0) {
        if (rename(idxpath, idxbak) != 0)
            return -1;
        staged = 1;
    }

    c.out = fopen(newpath, "w");
    if (c.out == NULL)
        goto cleanup;

    /* Build the new off/multi BESIDE the old ones, never over them: truncating
     * them before the store is committed by the rename below would leave them
     * emptied against the still-old store if the pass were killed. `off` survives
     * that (off_consistent size-checks it and store_value_at re-verifies the id,
     * so a bad one only costs a scan), but `multi` has no such check and
     * compact_recover does not rebuild it -- empty, it makes the export emit each
     * value of a multi-value record as a separate A|, so ONE record arrives on
     * every peer as several. Renamed after the store, they can only ever describe
     * a store that is already in place. */
    if (compact_path(a, "off", offp, sizeof(offp)) != 0 ||
        compact_path(a, "multi", multip, sizeof(multip)) != 0)
        goto cleanup;
    if (snprintf(offnew, sizeof offnew, "%s.new", offp) >= (int)sizeof offnew ||
        snprintf(multinew, sizeof multinew, "%s.new", multip) >= (int)sizeof multinew)
        goto cleanup;
    c.off_out = fopen(offnew, "w");
    c.multi_out = fopen(multinew, "w");
    if (c.off_out == NULL || c.multi_out == NULL)
        goto cleanup;

    if (store_each_record(a, compact_line, &c) != 0 || c.error)
        goto cleanup;

    if (store_side_close(c.out) != 0) {
        c.out = NULL;
        goto cleanup;
    }
    c.out = NULL;
    /* Pad "off" out to one slot per id EVER issued, not per live id. next_id
     * never regresses (a retained tombstone still names a deleted id), so when
     * the highest records were deleted the rebuilt file is shorter than
     * off_consistent's expectation -- and it compares sizes, so it answered "not
     * consistent" for the life of the index. off_append then never ran again and
     * every keyed read fell back to a full scan: correct, silent, and slow
     * (9 ms against 1 s on a large store). The padding is the absent sentinel,
     * which off_get already treats as "scan for it". */
    {
        long issued = (c.maxid + 1 > a->next_id) ? c.maxid : a->next_id - 1;
        while (c.last_off_id < issued) {
            off_write(c.off_out, -1);
            c.last_off_id++;
        }
    }
    if (store_side_close(c.off_out) != 0) {
        c.off_out = NULL;
        goto cleanup;
    }
    c.off_out = NULL;
    if (store_side_close(c.multi_out) != 0) {
        c.multi_out = NULL;
        goto cleanup;
    }
    c.multi_out = NULL;
    fold_mark(a, 1);                         /* no idx/ at all: no key to mark */

    if (rename(newpath, storepath) != 0)     /* commit: the store's linearization point */
        goto cleanup;
    staged = 0;                              /* committed: the fresh idx/ is now authoritative,
                                              * never roll back to the old index past here */
    /* Only now, with the store they describe in place. A failure here leaves the
     * OLD off/multi against the NEW store, the one safe direction: off is
     * size-checked and id-verified on use, and a multi naming ids the store still
     * holds only forces the slow path. */
    if (rename(offnew, offp) != 0 || rename(multinew, multip) != 0)
        goto cleanup;
    /* The old tree must stop being something recovery would RESTORE before it is
     * deleted, not after. Past the commit, idx/ is the authoritative tree; a kill
     * inside the rmtree below used to leave a half-deleted idx.bak that
     * compact_recover then put back OVER the good one, and every keyed lookup
     * afterwards returned a subset, exit 0, no warning. The rename is atomic and
     * takes the tree out of recovery's vocabulary; the rmtree that follows is not
     * atomic and no longer needs to be. A leftover idx.gone costs nothing and the
     * next compaction sweeps it. */
    if (rename(idxbak, idxgone) == 0)
        compact_rmtree(idxgone);
    else
        compact_rmtree(idxbak);              /* rename failed (same dir, so barely
                                              * possible): delete in place as before */

    /* B3 + I1: RETAIN hash-bearing delete AND key-detach tombstones (so an offline peer
     * can't resurrect a deleted record or re-attach a removed tag on the next folder
     * sync). Detached keys are already stripped from the rewritten store above. */
    if (tomb_keep_hashed_x(a, a->purge_deletes) != 0)
        goto cleanup;
    if (ktomb_keep_hashed_x(a, a->purge_deletes) != 0)
        goto cleanup;
    if (a->purge_deletes && edits_purge(a) != 0)  /* see edits_purge: a fact of a live
                                                   * record is KEPT, or an unsynced edit
                                                   * reverted and split on every device */
        goto cleanup;
    if (katt_keep_attached(a) != 0)    /* nor an attach time its attachment */
        goto cleanup;
    if (mts_forget_dead(a) != 0)       /* an edit time must not outlive its record */
        goto cleanup;

    /* next_id must NEVER regress. The retained hash-bearing tombstones above still
     * name deleted ids, so if the highest id(s) were deleted, c.maxid (live ids
     * only) can fall below a retained tombstone's id. Reusing that id makes the
     * next fresh record collide with the tombstone and be born suppressed --
     * invisible everywhere, then erased by the following compaction. The
     * pre-compaction next_id is always past every id ever issued, so keep the
     * larger of it and one-past-the-highest-live-id. */
    if (c.maxid + 1 > a->next_id)
        a->next_id = c.maxid + 1;
    if (store_save_next_id(a) != 0)
        goto cleanup;

    if (store_write_version(a) != 0)   /* refresh the format stamp to the current version */
        goto cleanup;
    a->compact_kept = c.kept;
    a->compact_dropped = c.dropped;
    rc = 0;

cleanup:
    if (c.out != NULL)
        fclose(c.out);
    if (c.off_out != NULL)
        fclose(c.off_out);
    if (c.multi_out != NULL)
        fclose(c.multi_out);
    if (rc != 0) {
        unlink(newpath);                 /* drop store.new if it was not committed */
        unlink(offnew);                  /* and the half-built accelerators beside it */
        unlink(multinew);
        if (staged) {                    /* pre-commit failure: restore the original index
                                          * so a failed compaction leaves keyed reads working */
            compact_rmtree(idxpath);     /* discard the half-built fresh idx/ */
            rename(idxbak, idxpath);     /* put the working copy back */
        }
    }
    return rc;
}

/* Compaction rewrites the whole store and rebuilds the index, so it holds the
 * exclusive writer lock for the entire operation. */
int ais_compact(ais *a)
{
    int rc;

    if (store_wlock(a) != 0)
        return -1;
    a->purge_deletes = 0;
    rc = compact_locked(a);
    store_wunlock(a);
    return rc;
}

int ais_compact_purge(ais *a)
{
    int rc;

    if (store_wlock(a) != 0)
        return -1;
    a->purge_deletes = 1;
    rc = compact_locked(a);
    a->purge_deletes = 0;                    /* never sticky: one call, one purge */
    store_wunlock(a);
    return rc;
}

/* Roll back a compaction that was KILLED mid-flight. compact_locked's cleanup path
 * covers a graceful mid-stream error, but a SIGKILL, an OOM kill or a power cut
 * never reaches it and leaves the dangerous shape: a half-built idx/ live, the
 * good tree orphaned in idx.bak, and get() reading idx/ with NO store fallback, so
 * every keyed lookup silently returns a SUBSET, exit 0, no warning.
 *
 * Restoring the staged tree is safe in BOTH windows: postings are keyed by id and
 * compaction preserves ids, so the pre-compaction tree is a superset of the
 * correct one, and the ids it holds for records the run had already dropped are
 * tombstoned, which every read filters out anyway.
 *
 * Returns 1 if it recovered, 0 if there was nothing to do, -1 on error. */
int compact_recover(ais *a)
{
    char idxpath[AIS_PATH_MAX], idxbak[AIS_PATH_MAX];
    struct stat st;

    if (compact_path(a, "idx", idxpath, sizeof(idxpath)) != 0 ||
        compact_path(a, "idx.bak", idxbak, sizeof(idxbak)) != 0)
        return -1;
    if (lstat(idxbak, &st) != 0)
        return 0;                            /* the common case: no debris */

    /* Take the writer lock only now that we know there is work: recovery is a
     * write, and opening an index must not serialize the lock-free readers. */
    if (store_wlock(a) != 0)
        return -1;
    if (lstat(idxbak, &st) != 0) {           /* another process just did it */
        store_wunlock(a);
        return 0;
    }
    if (compact_rmtree(idxpath) != 0 || rename(idxbak, idxpath) != 0) {
        store_wunlock(a);
        return -1;
    }
    store_wunlock(a);
    debug("recovered idx/ from idx.bak (a compaction was interrupted)");
    return 1;
}

/* On Apple's systems a release up to 0.3.48 could not file a key like "hôtel"
 * (key_prefix), nor then the other keys of its record, and every compaction failed on
 * it. The store has them: file them now. */
struct unfiled { ais *a; long last; };

static int unfiled_line(long id, const char *ts, const char *keys, const char *value, void *vp)
{
    struct unfiled *u = vp;
    char tok[AIS_KEY_MAX];
    const char *p = keys;
    int cut = 0;

    (void)ts; (void)value;
    if (id == u->last)
        return 0;                            /* the first line carries the keys */
    u->last = id;
    while (!cut && next_key(&p, tok))
        cut = ((unsigned char)tok[0] < 0x80 && (unsigned char)tok[1] >= 0x80);
    if (!cut || tomb_contains(u->a, id) != 0)
        return 0;
    for (p = keys; next_key(&p, tok); )
        if (ktomb_contains(u->a, id, tok) == 0 && post_insert(u->a, tok, id) != 0)
            debug("could not file record %ld under '%s'", id, tok);
    return 0;
}

static int file_unfiled(ais *a)
{
    struct unfiled u;

    u.a = a;
    u.last = 0;
    return store_each_record(a, unfiled_line, &u);
}

/* See compact.h. The mark is last, and inside idx/, so a compaction by an older
 * release takes it away with the tree it rebuilds. */
int compact_refold(ais *a)
{
    char idx[AIS_PATH_MAX];
    struct stat st;
    int filed, all, rc = 0;

    if (compact_path(a, "idx", idx, sizeof(idx)) != 0)
        return -1;
    filed = (lstat(idx, &st) == 0);
    all = filed && fold_mark(a, 0) == 0;
    if (!all && ktomb_older(a) == 0 && (!filed || post_refold(a, 0, 1) == 0))
        return 0;
    if (store_wlock(a) != 0)
        return -1;
    if ((filed && post_refold(a, all, 0) != 0) || ktomb_refold(a, filed, filed && !all) != 0 ||
        (AIS_SHARD_CHARS && all && file_unfiled(a) != 0) || (all && fold_mark(a, 1) != 0))
        rc = -1;
    store_wunlock(a);
    return rc;
}
