/* embed.c -- the FFI seam (see embed.h). Front-end glue, not engine internals:
 * it adapts the engine's streaming callbacks into a single result buffer for a
 * host in a garbage-collected language (Dart/Swift/Kotlin). The engine stays
 * streaming and stack-bounded; the heap allocations (the handle, result buffers,
 * a bundle read) live here, at the boundary where a result must be materialized
 * for the caller. */
#define _POSIX_C_SOURCE 200809L     /* strtok_r */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <signal.h>
#include <errno.h>

#include "ais.h"
#include "common.h"
#include "win.h"      /* ais_tmpfile */
#include "doc.h"
#include "embed.h"
#include "import.h"   /* import_links_fp: the links file importer */
#include "stats.h"   /* ais_count_live: the record count a front-end shows after a sync */
#include "find.h"
#include "locate.h"
#include "secret.h"
#include "store.h"
#include "sync.h"

void *ais_embed_open(const char *dir)
{
    ais *a;

    if (dir == NULL)
        return NULL;
    a = malloc(sizeof *a);
    if (a == NULL)
        return NULL;
    if (ais_open(a, dir) != 0) {
        free(a);
        return NULL;
    }
    ais_on_discard(a, ais_doc_discard_cb, a->dir);
    return a;
}

void ais_embed_close(void *handle)
{
    ais *a = handle;

    if (a == NULL)
        return;
    ais_close(a);
    free(a);
}

long ais_embed_store(void *handle, const char *keys, const char *value)
{
    if (handle == NULL || keys == NULL || value == NULL)
        return -1;
    /* One value -> one record. A multi-line value becomes a blob-backed
     * document (doc.c), as in the web and CLI front-ends. */
    return ais_put_value((ais *)handle, keys, value);
}

long ais_embed_store_encrypted(void *handle, const char *keys,
                               const char *value, const char *passphrase)
{
    char marked[AIS_SECRET_INLINE_BUF];
    long id;

    if (handle == NULL || value == NULL || passphrase == NULL)
        return -1;
    if (strlen(value) > AIS_SECRET_INLINE_MAX)
        return -1;                          /* the one cap every front-end names */
    if (secret_encrypt((const unsigned char *)value, strlen(value),
                       (const unsigned char *)passphrase, strlen(passphrase),
                       marked, sizeof marked) < 0)
        return -1;                          /* crypto not built, or value too large */
    id = ais_put((ais *)handle, (keys != NULL) ? keys : "", marked);
    secret_wipe(marked, sizeof marked);
    return id;
}

char *ais_embed_reveal(const char *marked_value, const char *passphrase)
{
    unsigned char buf[AIS_LINE_MAX];
    long n;
    char *out = NULL;

    if (marked_value == NULL || passphrase == NULL)
        return NULL;
    n = secret_decrypt(marked_value, (const unsigned char *)passphrase,
                       strlen(passphrase), buf, sizeof buf);
    if (n >= 0) {
        out = malloc((size_t)n + 1);
        if (out != NULL) {
            memcpy(out, buf, (size_t)n);
            out[n] = '\0';
        }
    }
    secret_wipe(buf, sizeof buf);          /* don't leave the cleartext on the stack */
    return out;
}

int ais_embed_del(void *handle, long id)
{
    if (handle == NULL)
        return -1;
    /* The payload goes with the record: ais_del hands every value to the
     * disposer this seam registered in ais_embed_open, once the delete has
     * actually happened. Doing it here first meant a refused delete had already
     * destroyed the file of a record that stayed. */
    return ais_del((ais *)handle, id);
}

int ais_embed_untag(void *handle, const char *tag)
{
    if (handle == NULL || tag == NULL || tag[0] == '\0')
        return -1;
    return ais_untag_key((ais *)handle, tag);
}

int ais_embed_rename_tag(void *handle, const char *tag, const char *to)
{
    if (handle == NULL || tag == NULL || to == NULL)
        return -1;
    return ais_rename_key((ais *)handle, tag, to);
}

int ais_embed_update(void *handle, long id, const char *keys)
{
    if (handle == NULL || keys == NULL)
        return -1;
    return ais_update((ais *)handle, id, keys);
}

int ais_embed_set_value(void *handle, long id, const char *old_value,
                        const char *new_value)
{
    if (handle == NULL || old_value == NULL || new_value == NULL)
        return -1;
    return ais_set_value((ais *)handle, id, old_value, new_value);
}

int ais_embed_set_value_text(void *handle, long id, const char *old_value,
                             const char *text, char *newval, int nvsz)
{
    if (handle == NULL || old_value == NULL || text == NULL)
        return -1;
    return ais_set_value_text((ais *)handle, id, old_value, text,
                              newval, nvsz > 0 ? (size_t)nvsz : 0);
}

int ais_embed_set_value_locked(void *handle, long id, const char *old_value,
                               const char *text, const char *passphrase,
                               char *newval, int nvsz)
{
    return ais_set_value_locked((ais *)handle, id, old_value, text, passphrase,
                                newval, nvsz > 0 ? (size_t)nvsz : 0);
}

char *ais_embed_doc_read(void *handle, const char *value)
{
    char *body;
    size_t len;

    if (handle == NULL || value == NULL)
        return NULL;
    body = ais_doc_read((ais *)handle, value, &len);
    if (body == NULL)
        return NULL;
    /* An editor's read, not a viewer's: refuse what a text field would mangle.
     * Binary or non-UTF-8 content would come back as replacement characters and
     * saving those destroys the original bytes; a huge body would be three
     * copies on a phone's UI isolate. The blob itself stays intact either way. */
    if (len > AIS_EMBED_DOC_EDIT_MAX || !ais_doc_text_ok(body, len)) {
        free(body);
        return NULL;
    }
    return body;
}

static int embed_pull(void *handle, const char *url, const char *token, int bidir)
{
    ais *a = handle;
    char host[128];
    int port, r;

    if (a == NULL || url == NULL || token == NULL)
        return -1;                          /* bad args */
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);               /* a dropped peer must not kill the host app */
#endif
    if (sync_parse_url(url, host, sizeof host, &port) != 0)
        return -1;                          /* malformed url */
    r = sync_pull(a, host, port, token, 10, bidir);         /* 10s LAN timeout */
    if (r == AIS_SYNC_PARTIAL)
        return 1;                           /* we merged theirs; they did not get ours */
    if (r == AIS_SYNC_AGAIN)
        return 2;                           /* both merged, but one more round is needed */
    if (r != 0)
        return -2;                          /* unreachable, wrong token, or timeout */
    return 0;                               /* merged (and, if bidir, sent back) */
}

int ais_embed_pull(void *handle, const char *url, const char *token)
{ return embed_pull(handle, url, token, 0); }

int ais_embed_sync_pull(void *handle, const char *url, const char *token)
{ return embed_pull(handle, url, token, 1); }

int ais_embed_url_is_local(const char *url)
{ return url == NULL ? -1 : sync_url_is_local(url); }

/* ---- tag sync (embed.h) ---- */

static char *tag_text(int code, const sync_tag_stats *st)
{
    char buf[96];

    snprintf(buf, sizeof buf, "%d %ld %ld %ld", code, st->sent, st->arrived, st->tagged);
    return strdup(buf);
}

char *ais_embed_tag_count(void *handle, const char *tag)
{
    char buf[64];
    long records = 0, locked = 0;

    if (handle == NULL || tag == NULL || sync_tag_count(handle, tag, &records, &locked) != 0)
        return NULL;
    snprintf(buf, sizeof buf, "%ld %ld", records, locked);
    return strdup(buf);
}

char *ais_embed_sync_serve_tag(void *handle, int port, const char *token, const char *tag)
{
    sync_tag_stats st = { 0, 0, 0 };
    int r, code;

    if (handle == NULL || token == NULL || tag == NULL || !ais_scope_key_ok(tag))
        return tag_text(-1, &st);
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    r = sync_serve_tag(handle, port, token, tag, 300, &st);   /* 300 s, as embed_serve */
    if (r == -2)                    code = -3;                /* the port is busy */
    else if (r == AIS_SYNC_PARTIAL) code = 1;
    else if (r == AIS_SYNC_AGAIN)   code = 2;
    else if (r != 0)                code = -2;
    else                            code = 0;
    return tag_text(code, &st);
}

char *ais_embed_sync_pull_tag(void *handle, const char *url, const char *token,
                              const char *tag)
{
    sync_tag_stats st = { 0, 0, 0 };
    char host[128];
    int port, r, code;

    if (handle == NULL || url == NULL || token == NULL || tag == NULL ||
        !ais_scope_key_ok(tag) || sync_parse_url(url, host, sizeof host, &port) != 0)
        return tag_text(-1, &st);
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    r = sync_pull_tag(handle, host, port, token, tag, 10, &st);   /* 10 s, as embed_pull */
    if (r == AIS_SYNC_PARTIAL)    code = 1;
    else if (r == AIS_SYNC_AGAIN) code = 2;
    else if (r != 0)              code = -2;
    else                          code = 0;
    return tag_text(code, &st);
}

static int embed_serve(void *handle, int port, const char *token, int bidir)
{
    ais *a = handle;
    int r;

    if (a == NULL || token == NULL)
        return -1;                          /* bad args */
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);               /* a peer that vanishes mid-write must not kill the app */
#endif
    /* 300s, not 120: the peer has to unlock a phone, open the camera, wait out a
     * cold start and confirm, and two minutes ran out before it joined. */
    r = sync_serve(a, port, token, 300, bidir);
    if (r == -2) return -3;                 /* the port is busy (bind failed) -- fast, not a timeout */
    if (r == AIS_SYNC_PARTIAL) return 1;    /* they got ours; we did not get theirs */
    if (r == AIS_SYNC_AGAIN)   return 2;    /* both merged, but one more round is needed */
    if (r != 0)  return -2;                 /* no peer completed: timeout, wrong token, or error */
    return 0;                               /* a peer pulled (and, if bidir, we merged theirs) */
}

int ais_embed_serve(void *handle, int port, const char *token)
{ return embed_serve(handle, port, token, 0); }

int ais_embed_sync_serve(void *handle, int port, const char *token)
{ return embed_serve(handle, port, token, 1); }

/* ---- file bundle: write the whole index to a FILE and merge one back -------
 * The same assembly + merge as LAN sync (sync.c), but PLAINTEXT: no AEAD, no
 * passphrase, so there is no wrong-secret failure class. Encrypted VALUES stay
 * opaque -- already "aisc:" ciphertext in the store, carried as-is: the envelope
 * is open, the secret values remain sealed. */
long ais_embed_count(void *handle)
{
    long n = 0;

    if (handle == NULL)
        return -1;
    return (ais_count_live((ais *)handle, &n) == 0) ? n : -1;
}

int ais_embed_export_bundle(void *handle, const char *path)
{
    ais *a = handle;
    uint8_t *blob = NULL;
    size_t blen = 0, wrote;
    FILE *f;

    if (a == NULL || path == NULL)
        return -1;                              /* bad args */
    if (sync_export_plain(a, &blob, &blen) != 0)
        return -1;                              /* assembly failed (or crypto/POSIX absent) */
    f = fopen(path, "wb");
    if (f == NULL) { free(blob); return -1; }   /* destination not writable */
    wrote = fwrite(blob, 1, blen, f);
    free(blob);
    if (wrote != blen) { fclose(f); return -1; }
    if (fclose(f) != 0) return -1;              /* flush/close error = incomplete file */
    return 0;
}

int ais_embed_import_bundle(void *handle, const char *path)
{
    ais *a = handle;
    FILE *f;
    long size;
    uint8_t *blob;
    size_t got;
    int rc;

    if (a == NULL || path == NULL)
        return -1;                              /* bad args */
    f = fopen(path, "rb");
    if (f == NULL)
        return -1;                              /* missing / unreadable */
    if (fseek(f, 0, SEEK_END) != 0 || (size = ftell(f)) < 0 ||
        fseek(f, 0, SEEK_SET) != 0) { fclose(f); return -1; }
    /* honour the same size cap both sides enforce on the wire (sync.h) */
    if (size == 0 || (unsigned long)size > AIS_SYNC_MAX_BLOB) { fclose(f); return -1; }
    blob = malloc((size_t)size);
    if (blob == NULL) { fclose(f); return -1; }
    got = fread(blob, 1, (size_t)size, f);
    fclose(f);
    if (got != (size_t)size) { free(blob); return -1; }

    /* Plaintext merge (the same tombstone-union LWW). -1 = I/O / bad args; -2 = an
     * unrecognized version byte, so a GUI can say "old/newer bundle format". No
     * wrong-secret (-3) case: the bundle is not sealed. */
    rc = sync_import_plain(a, blob, got);
    free(blob);
    if (rc == 0)  return 0;
    if (rc == -2) return -2;                    /* version mismatch */
    return -1;                                  /* malformed / I/O */
}

long ais_embed_import_links(void *handle, const char *path, char *marker, size_t msz)
{
    ais *a = handle;
    FILE *in;
    const char *m = "";
    long n, skipped = 0;

    if (a == NULL || path == NULL)
        return -1;
    in = fopen(path, "rb");
    if (in == NULL)
        return -1;
    n = import_links_fp(a, in, &skipped, &m);
    fclose(in);
    if (marker != NULL && msz > 0)
        snprintf(marker, msz, "%s", m);
    if (n == AIS_IMPORT_TMP)
        return -1;                              /* -2, -4, -5 pass through as named */
    return n;
}

long ais_embed_next_id(void *handle)
{
    ais *a = handle;

    if (a == NULL || store_load_next_id(a) != 0)
        return -1;
    return a->next_id;
}

int ais_embed_sync_folder(void *handle, const char *folder)
{
    return ais_embed_sync_folder_force(handle, folder, 0);
}

int ais_embed_sync_folder_force(void *handle, const char *folder, int force)
{
    ais *a = handle;
    if (a == NULL || folder == NULL)
        return -1;
    return sync_folder_once_force(a, folder, force);  /* import peers, (re)write own; clone-heal */
}

char *ais_embed_display(void *handle, const char *value)
{
    char *out;

    if (handle == NULL || value == NULL)
        return NULL;
    out = malloc(AIS_LINE_MAX);            /* generous preview cap */
    if (out == NULL)
        return NULL;
    ais_doc_display((ais *)handle, value, out, AIS_LINE_MAX);
    return out;                            /* content-or-verbatim; never NULL here */
}

void ais_embed_free(char *buf)
{
    if (buf != NULL)
        secret_wipe(buf, strlen(buf));     /* it may be a revealed secret */
    free(buf);
}

/* ---- recall: gather "id|value\n" lines into a grown buffer --------------- */
struct buf { char *p; size_t len, cap; };

static int buf_add(struct buf *b, const char *s, size_t n)
{
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 1024;
        char *q;
        while (cap < b->len + n + 1)
            cap *= 2;
        q = realloc(b->p, cap);
        if (q == NULL)
            return -1;
        b->p = q;
        b->cap = cap;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
    return 0;
}

struct rec_ctx { ais *a; struct buf *b; int oom; };

static char *buf_finish(struct buf *b, int oom);   /* defined below */

static int on_value(long id, const char *value, void *vp)
{
    struct rec_ctx *c = vp;
    char head[32];
    int n = snprintf(head, sizeof head, "%ld|", id);

    if (n < 0 || buf_add(c->b, head, (size_t)n) < 0 ||
        buf_add(c->b, value, strlen(value)) < 0 || buf_add(c->b, "\n", 1) < 0)
        c->oom = 1;
    return c->oom ? -1 : 0;
}

static int on_id(long id, void *vp)
{
    struct rec_ctx *c = vp;

    ais_record(c->a, id, on_value, c);
    return c->oom ? -1 : 0;
}

char *ais_embed_recall_page(void *handle, const char *keys, int or_mode,
                            long after, int count)
{
    ais *a = handle;
    char kbuf[AIS_LINE_MAX];
    char *kv[AIS_KEYS_MAX];
    int nkeys = 0;
    char *tok, *save;
    struct buf b = { NULL, 0, 0 };
    struct rec_ctx c;

    if (a == NULL || keys == NULL || strlen(keys) >= sizeof kbuf)
        return NULL;
    strcpy(kbuf, keys);                 /* mutable copy: ais_get tokenizes in place */

    for (tok = strtok_r(kbuf, " ", &save); tok != NULL && nkeys < AIS_KEYS_MAX;
         tok = strtok_r(NULL, " ", &save))
        kv[nkeys++] = tok;

    c.a = a; c.b = &b; c.oom = 0;
    /* or_mode: 0 = AND (intersection), 1 = OR (union); no automatic relaxation.
     * AFTER/COUNT page it: emit the COUNT records with id > AFTER (0/0 = the
     * whole set); the host passes the page's largest id back as AFTER. */
    if (nkeys > 0)
        ais_search(a, kv, nkeys, or_mode ? AIS_OR : AIS_AND,
                   after, count, on_id, &c);

    return buf_finish(&b, c.oom);
}

char *ais_embed_recall(void *handle, const char *keys, int or_mode)
{
    return ais_embed_recall_page(handle, keys, or_mode, 0, 0);   /* whole set */
}

/* ---- find: content search over values, captured from ais_find's stream ---- */
/* Same "id|value\n" line format as recall. The capture goes through ais_tmpfile()
 * (tmpfile() on POSIX, a win.h shim on Windows; open_memstream is POSIX only):
 * ais_find writes to it, then the file is read back. */
char *ais_embed_find(void *handle, const char *needle)
{
    ais *a = handle;
    FILE *tmp;
    long size;
    char *out;
    size_t got;

    if (a == NULL || needle == NULL)
        return NULL;
    tmp = ais_tmpfile();
    if (tmp == NULL)
        return NULL;
    if (ais_find(a, needle, tmp) < 0) { fclose(tmp); return NULL; }
    if (fflush(tmp) != 0 || fseek(tmp, 0, SEEK_END) != 0 ||
        (size = ftell(tmp)) < 0 || fseek(tmp, 0, SEEK_SET) != 0) {
        fclose(tmp);
        return NULL;
    }
    out = malloc((size_t)size + 1);         /* +1 for the NUL ("" when size == 0) */
    if (out == NULL) { fclose(tmp); return NULL; }
    got = fread(out, 1, (size_t)size, tmp);
    fclose(tmp);
    if (got != (size_t)size) { free(out); return NULL; }   /* short read */
    out[size] = '\0';
    return out;
}

/* Return an empty "" buffer instead of NULL so the host sees "no rows", not an
 * error; NULL is reserved for bad args / OOM. */
static char *buf_finish(struct buf *b, int oom)
{
    if (oom) {
        free(b->p);
        return NULL;
    }
    if (b->p == NULL) {
        b->p = malloc(1);
        if (b->p != NULL)
            b->p[0] = '\0';
    }
    return b->p;
}

/* ---- timeline / tags: same line formats as /api/timeline and /api/tags ---- */
struct emit_ctx { struct buf *b; int oom; };

static int tl_emit(long id, const char *ts, const char *keys,
                   const char *value, void *vp)
{
    struct emit_ctx *c = vp;
    char head[32];
    int n = snprintf(head, sizeof head, "%ld|", id);

    if (n < 0 || buf_add(c->b, head, (size_t)n) < 0 ||
        buf_add(c->b, ts, strlen(ts)) < 0     || buf_add(c->b, "|", 1) < 0 ||
        buf_add(c->b, keys, strlen(keys)) < 0 || buf_add(c->b, "|", 1) < 0 ||
        buf_add(c->b, value, strlen(value)) < 0 || buf_add(c->b, "\n", 1) < 0)
        c->oom = 1;
    return c->oom ? -1 : 0;
}

static int tag_emit(const char *key, long count, void *vp)
{
    struct emit_ctx *c = vp;
    char head[32];
    int n = snprintf(head, sizeof head, "%ld|", count);

    if (n < 0 || buf_add(c->b, head, (size_t)n) < 0 ||
        buf_add(c->b, key, strlen(key)) < 0 || buf_add(c->b, "\n", 1) < 0)
        c->oom = 1;
    return c->oom ? -1 : 0;
}

char *ais_embed_timeline(void *handle, long before_id, int count,
                         const char *from, const char *to)
{
    struct buf b = { NULL, 0, 0 };
    struct emit_ctx c = { &b, 0 };

    if (handle == NULL)
        return NULL;
    ais_timeline((ais *)handle, before_id, count,
                 from ? from : "", to ? to : "", tl_emit, &c);
    return buf_finish(&b, c.oom);
}

char *ais_embed_timeline_key(void *handle, const char *key, long before_id,
                             int count, const char *from, const char *to)
{
    struct buf b = { NULL, 0, 0 };
    struct emit_ctx c = { &b, 0 };

    if (handle == NULL || key == NULL || key[0] == '\0')
        return NULL;
    ais_timeline_key((ais *)handle, key, before_id, count,
                     from ? from : "", to ? to : "", tl_emit, &c);
    return buf_finish(&b, c.oom);
}

char *ais_embed_due(void *handle, const char *today)
{
    struct buf b = { NULL, 0, 0 };
    struct emit_ctx c = { &b, 0 };

    if (handle == NULL)
        return NULL;
    ais_due((ais *)handle, (today && today[0]) ? today : NULL, tl_emit, &c);
    return buf_finish(&b, c.oom);
}

char *ais_embed_tags_page(void *handle, long after_count, const char *after_key,
                          int count)
{
    struct buf b = { NULL, 0, 0 };
    struct emit_ctx c = { &b, 0 };

    if (handle == NULL)
        return NULL;
    /* after_key "" (or NULL) means the first page: no cursor. Each row is
     * "count|key", so the host reads the last row to seed the next call. */
    ais_tags_page((ais *)handle, after_count,
                  (after_key && after_key[0]) ? after_key : NULL,
                  count, tag_emit, &c);
    return buf_finish(&b, c.oom);
}

char *ais_embed_tags(void *handle)
{
    return ais_embed_tags_page(handle, 0, NULL, 0);   /* whole cloud */
}

char *ais_embed_tags_prefix(void *handle, const char *prefix, int count)
{
    struct buf b = { NULL, 0, 0 };
    struct emit_ctx c = { &b, 0 };

    if (handle == NULL || prefix == NULL || count < 1 || count > AIS_TAGS_PREFIX_MAX)
        return NULL;
    ais_tags_prefix((ais *)handle, prefix, count, tag_emit, &c);   /* -1: nothing starts so, "" */
    return buf_finish(&b, c.oom);
}

/* ---- synonyms ------------------------------------------------------------ */
static int syn_emit(const char *group, void *vp)
{
    struct emit_ctx *c = vp;

    if (buf_add(c->b, group, strlen(group)) < 0 || buf_add(c->b, "\n", 1) < 0)
        c->oom = 1;
    return c->oom ? -1 : 0;
}

char *ais_embed_synonyms(void *handle)
{
    struct buf b = { NULL, 0, 0 };
    struct emit_ctx c = { &b, 0 };

    if (handle == NULL)
        return NULL;
    ais_synonyms((ais *)handle, syn_emit, &c);
    return buf_finish(&b, c.oom);
}

int ais_embed_synonym_add(void *handle, const char *tag, const char *other)
{
    return (handle == NULL) ? -1 : ais_synonym_add((ais *)handle, tag, other);
}

int ais_embed_synonym_del(void *handle, const char *tag)
{
    return (handle == NULL) ? -1 : ais_synonym_del((ais *)handle, tag);
}

/* ---- keys: a record's CURRENT (visible) keys, by id ---------------------- */
/* The store line's keys field records every key ATTACHED (an attach rewrites it;
 * see LAYOUT.md), not which are still live: a DETACH leaves the key in the field
 * and records a ktomb entry, and only compaction strips it. So the live set is
 * derived as recall does -- a key belongs to id iff ais_get finds id under it:
 * enumerate candidates with ais_tags, membership-test each. */
struct keys_member { long want; int found; };

static int keys_hit(long id, void *vp)
{
    struct keys_member *m = vp;

    if (id != m->want)
        return 0;
    m->found = 1;
    return -1;                              /* id is under this key; stop */
}

struct keys_ctx { ais *a; long want; struct buf *b; int n, oom; };

static int keys_tag(const char *key, long count, void *vp)
{
    struct keys_ctx *c = vp;
    struct keys_member m;
    char kbuf[AIS_LINE_MAX];
    char *kv[1];

    (void)count;
    if (strlen(key) >= sizeof kbuf)
        return 0;                           /* skip an absurdly long key */
    strcpy(kbuf, key);                      /* ais_get tokenizes in place */
    kv[0] = kbuf;
    m.want = c->want; m.found = 0;
    ais_get(c->a, kv, 1, AIS_AND, keys_hit, &m);
    if (m.found) {
        if ((c->n && buf_add(c->b, " ", 1) < 0) ||
            buf_add(c->b, key, strlen(key)) < 0)
            c->oom = 1;
        else
            c->n++;
    }
    return c->oom ? -1 : 0;
}

char *ais_embed_keys(void *handle, long id)
{
    struct buf b = { NULL, 0, 0 };
    struct keys_ctx c;

    if (handle == NULL)
        return NULL;
    c.a = (ais *)handle; c.want = id; c.b = &b; c.n = 0; c.oom = 0;
    ais_tags((ais *)handle, keys_tag, &c);
    return buf_finish(&b, c.oom);           /* "" if id has no visible keys */
}

struct many_ctx { const long *ids; struct buf *b; int n, oom; };

static int many_hit(long id, const char *key, void *vp)
{
    struct many_ctx *c = vp;
    int lo = 0, hi = c->n - 1;

    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if (c->ids[mid] == id) {
            struct buf *b = &c->b[mid];
            if ((b->len && buf_add(b, " ", 1) < 0) || buf_add(b, key, strlen(key)) < 0)
                c->oom = 1;
            return c->oom ? -1 : 0;
        }
        if (c->ids[mid] < id)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return 0;
}

static int long_asc(const void *pa, const void *pb)
{
    long a = *(const long *)pa, b = *(const long *)pb;
    return a < b ? -1 : a > b;
}

char *ais_embed_keys_many(void *handle, const char *ids)
{
    struct buf out = { NULL, 0, 0 };
    struct buf *per = NULL;
    long *id = NULL;
    struct many_ctx c;
    const char *p;
    int n = 0, i, m, oom = 0;

    if (handle == NULL || ids == NULL)
        return NULL;
    id = malloc(AIS_EMBED_KEYS_MANY * sizeof id[0]);
    if (id == NULL)
        return NULL;
    for (p = ids; *p != '\0'; ) {
        char *end;
        long v;
        if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') { p++; continue; }
        if (*p < '0' || *p > '9' || n == AIS_EMBED_KEYS_MANY)
            goto bad;
        errno = 0;
        v = strtol(p, &end, 10);
        if (errno != 0 || v <= 0 ||
            (*end != '\0' && *end != ' ' && *end != '\t' && *end != '\n' && *end != '\r'))
            goto bad;
        id[n++] = v;
        p = end;
    }
    qsort(id, (size_t)n, sizeof id[0], long_asc);
    for (i = 0, m = 0; i < n; i++)             /* distinct */
        if (m == 0 || id[m - 1] != id[i])
            id[m++] = id[i];
    n = m;
    per = calloc(n > 0 ? (size_t)n : 1, sizeof per[0]);
    if (per == NULL)
        goto bad;
    c.ids = id; c.b = per; c.n = n; c.oom = 0;
    if (ais_keys_of_ids((ais *)handle, id, n, many_hit, &c) != 0 && !c.oom) {
        for (i = 0; i < n; i++) free(per[i].p);
        free(per);
        goto bad;                              /* the engine could not answer */
    }
    oom = c.oom;
    for (i = 0; i < n && !oom; i++) {
        char num[32];
        int k = snprintf(num, sizeof num, "%ld|", id[i]);
        if (buf_add(&out, num, (size_t)k) < 0 ||
            (per[i].len && buf_add(&out, per[i].p, per[i].len) < 0) ||
            buf_add(&out, "\n", 1) < 0)
            oom = 1;
    }
    for (i = 0; i < n; i++) free(per[i].p);
    free(per);
    free(id);
    return buf_finish(&out, oom);
bad:
    free(id);
    return NULL;
}

int ais_embed_compact(void *handle, int forget)
{
    ais *a = handle;

    if (a == NULL)
        return -1;
    return forget ? ais_compact_purge(a) : ais_compact(a);
}

int ais_embed_default_set(const char *dir)
{
    return ais_default_set(dir);
}

/* Resolve the same index the CLI would open with no -f (see embed.h). */
int ais_embed_locate(char *out, size_t outsz)
{
    return ais_locate(NULL, out, outsz);
}
