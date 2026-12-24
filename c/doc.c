/* doc.c -- document (blob) storage, shared by every front-end (see doc.h).
 *
 * A multi-line body does not belong inline in the line-oriented store, so it is
 * written to its own file under blobs/ and the record holds only the relative
 * path. The three GUIs and the CLI all route multi-line input through
 * ais_put_value(), so one paste is one record everywhere.
 *
 * die()-free: a socket server and a linked library must survive a write error,
 * so every path returns -1 instead of exiting. */
#define _POSIX_C_SOURCE 200809L     /* mkdir, access, open */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>

#include "common.h"
#include "doc.h"
#include "compact.h"      /* tomb_contains: a deleted record takes no part */
#include "store.h"        /* store_each_record, multi_contains */
#include "secret.h"       /* secret_shred_blob: the encrypted half of ais_doc_discard */
#include "win.h"          /* mkdir shim on native Windows; empty on POSIX */

#if defined(__has_include) && __has_include("crypto/monocypher.h")
#  define DOC_HAVE_CRYPTO 1
#  include "crypto/ais_crypto.h"   /* aisc_random: rand_s on Windows, urandom elsewhere */
#endif

/* Eight hex digits of randomness that make a blob name unique AT BIRTH.
 *
 * Two devices saving a document in the same second used to mint the same name
 * for different bodies, and the importer's rename then changed the arriving
 * record's VALUE -- which is its identity across devices, so it became a new
 * record on every peer, which minted another name, forever. Documents are like
 * notes in a notes app: one save is one note, kept apart from every other save,
 * so the fix belongs at the mint and not in a merge rule.
 *
 * Per BLOB, not per device: the device id is a stub in builds without the crypto
 * module while blobs are minted in all of them, a per-blob tag needs nothing
 * persisted (a cloned index heals with no help), and no device identity leaks
 * into an index handed to someone else. */
static void blob_tag(char out[9])
{
    unsigned char b[4];
    int got = 0;
#ifdef DOC_HAVE_CRYPTO
    got = (aisc_random(b, sizeof b) == AISC_OK);
#endif
    if (!got) {
        /* No RNG in this build: still unique in practice, and a repeat only
         * falls back on the free-name loop below. */
        static unsigned long counter;
        unsigned long m = (unsigned long)getpid() ^ (unsigned long)time(NULL) ^ (counter += 0x9e3779b9UL);
        b[0] = (unsigned char)(m); b[1] = (unsigned char)(m >> 8);
        b[2] = (unsigned char)(m >> 16); b[3] = (unsigned char)(m >> 24);
    }
    snprintf(out, 9, "%02x%02x%02x%02x", b[0], b[1], b[2], b[3]);
}

FILE *ais_blob_fopen(const char *path, int rw)
{
    struct stat st;
    FILE *f;
    int fd;

    if (path == NULL)
        return NULL;
    if (lstat(path, &st) != 0)
        return NULL;                       /* absent: the ordinary case, no noise */
    if (!S_ISREG(st.st_mode)) {
        fprintf(stderr, "ais: warning: %s is not a regular file; it is not read, "
                        "written or sent to a peer\n", path);
        return NULL;
    }
#ifdef O_NOFOLLOW
    fd = open(path, (rw ? O_RDWR : O_RDONLY) | O_NOFOLLOW);
    if (fd < 0) {                          /* ELOOP: swapped for a symlink just now */
        if (errno == ELOOP)
            fprintf(stderr, "ais: warning: %s is a symbolic link; it is not read, "
                            "written or sent to a peer\n", path);
        return NULL;
    }
    f = fdopen(fd, rw ? "r+b" : "rb");
    if (f == NULL) { close(fd); return NULL; }
#else
    f = fopen(path, rw ? "r+b" : "rb");    /* no O_NOFOLLOW here: the lstat stands */
    if (f == NULL)
        return NULL;
    fd = fileno(f);
#endif
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        fclose(f);
        return NULL;
    }
    return f;
}

int ais_blob_rel_ok(const char *rel)
{
    const char *seg, *p;

    if (rel == NULL || strncmp(rel, "blobs/", 6) != 0)
        return 0;
    seg = rel + 6;
    if (seg[0] == '\0' || strcmp(seg, ".") == 0 || strcmp(seg, "..") == 0)
        return 0;
    for (p = seg; *p != '\0'; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '/' || c == '\\' || c < 0x20)
            return 0;                      /* a second segment, or an unprintable byte */
    }
    return 1;
}

int ais_doc_blobname_ext(const ais *a, const char *ext, char *relval, size_t rvsz,
                         char *blobpath, size_t bpsz)
{
    char dirpath[AIS_PATH_MAX];
    char ts[32], tag[9];
    time_t now;
    struct tm *lt;
    int seq;

    if (a == NULL || ext == NULL)
        return -1;
    if (snprintf(dirpath, sizeof(dirpath), "%s/blobs", a->dir) >= (int)sizeof(dirpath))
        return -1;
    if (mkdir(dirpath, 0777) != 0 && errno != EEXIST)
        return -1;

    /* Local timestamp, so blobs/ sorts chronologically, then "~" and a random
     * tag so no two devices ever mint one name for two documents. The -N suffix
     * stays as the local free-name loop. The extension marks the kind (.txt
     * plain, .aisc encrypted). Older, untagged names keep working everywhere and
     * are never rewritten: nothing about this migrates. */
    now = time(NULL);
    lt = localtime(&now);
    if (lt == NULL || strftime(ts, sizeof(ts), "%Y-%m-%d-%H%M%S", lt) == 0)
        return -1;
    blob_tag(tag);
    for (seq = 1; seq < 10000; seq++) {
        if (seq == 1)
            snprintf(relval, rvsz, "blobs/%s~%s.%s", ts, tag, ext);
        else
            snprintf(relval, rvsz, "blobs/%s~%s-%d.%s", ts, tag, seq, ext);
        /* relval was minted on the line above, so it is ours, not input. */
        if (snprintf(blobpath, bpsz, "%s/%s", a->dir, relval) >= (int)bpsz)
            return -1;
        if (access(blobpath, F_OK) != 0)
            return 0;                      /* a free name */
    }
    return -1;                             /* 10000 blobs in one second: give up */
}

/* Do the two files hold exactly the same bytes? Blobs are immutable, so this is
 * the whole question when a name arrives that is already taken. */
static int files_equal(const char *pa, const char *pb)
{
    FILE *fa, *fb;
    struct stat sa, sb;
    char ba[8192], bb[8192];
    int eq = 1;

    if (stat(pa, &sa) != 0 || stat(pb, &sb) != 0 || sa.st_size != sb.st_size)
        return 0;
    fa = ais_blob_fopen(pa, 0);            /* PA is under blobs/: never a symlink */
    if (fa == NULL) return 0;
    fb = fopen(pb, "rb");                  /* PB is the temp this process wrote */
    if (fb == NULL) { fclose(fa); return 0; }
    for (;;) {
        size_t na = fread(ba, 1, sizeof ba, fa);
        size_t nb = fread(bb, 1, sizeof bb, fb);
        if (na != nb || (na > 0 && memcmp(ba, bb, na) != 0)) { eq = 0; break; }
        if (na == 0) break;
    }
    if (ferror(fa) || ferror(fb)) eq = 0;
    fclose(fa); fclose(fb);
    return eq;
}

/* FNV-1a over the body, as 16 hex digits. Used to name a body whose preferred
 * name is taken by DIFFERENT content: derived from the bytes alone, so two
 * devices resolving the same clash land on the same name with nothing shared
 * between them, and the mesh settles instead of minting a new pair every round. */
static int blob_body_hash(const char *path, char out[17])
{
    unsigned long long h = 1469598103934665603ULL;   /* FNV-1a 64 offset basis */
    unsigned char buf[8192];
    size_t n;
    FILE *f = fopen(path, "rb");

    if (f == NULL)
        return -1;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
        size_t i;
        for (i = 0; i < n; i++) {
            h ^= (unsigned long long)buf[i];
            h *= 1099511628211ULL;
        }
    }
    if (ferror(f)) { fclose(f); return -1; }
    fclose(f);
    snprintf(out, 17, "%016llx", h);
    return 0;
}

/* Place an arriving document body (already written to TMPPATH) under <dir>/blobs/,
 * and report the relative value the record should carry in OUTREL.
 *
 * Blobs are immutable and identified by OCCURRENCE, like notes in a notes app:
 * two people writing the same words wrote two notes, and one save is never
 * merged into another. So an existing file is never overwritten, and both bodies
 * are kept:
 *
 *     name free                    -> take it, the record's value is unchanged
 *     name taken, same bytes       -> one document that arrived twice: drop the copy
 *     name taken, different bytes  -> blobs/<stem>~<body hash><ext>, both kept
 *
 * Only a name minted before blob names carried a random tag can reach the third
 * case. TMPPATH is consumed either way (renamed into place, or unlinked).
 * Returns 0, or -1 leaving TMPPATH for the caller to clean up. */
int ais_doc_blob_place(const char *dir, const char *rel, const char *tmppath,
                       char *outrel, size_t osz)
{
    char blobsdir[AIS_PATH_MAX], target[AIS_PATH_MAX], cand[AIS_PATH_MAX];
    char hash[17];
    const char *base, *dot;
    int stemlen, seq;

    if (dir == NULL || rel == NULL || tmppath == NULL || outrel == NULL)
        return -1;
    if (!ais_blob_rel_ok(rel))
        return -1;                                  /* keep the write inside blobs/ */
    base = rel + 6;
    if (snprintf(blobsdir, sizeof blobsdir, "%s/blobs", dir) >= (int)sizeof blobsdir)
        return -1;
    if (mkdir(blobsdir, 0777) != 0 && errno != EEXIST)
        return -1;
    /* base passed ais_blob_rel_ok above: one segment, so this stays in blobs/. */
    if (snprintf(target, sizeof target, "%s/%s", blobsdir, base) >= (int)sizeof target)
        return -1;

    if (access(target, F_OK) != 0) {                /* free: the ordinary case */
        if (rename(tmppath, target) != 0)
            return -1;
        return (snprintf(outrel, osz, "blobs/%s", base) < (int)osz) ? 0 : -1;
    }
    if (files_equal(target, tmppath)) {             /* the same document, again */
        unlink(tmppath);
        return (snprintf(outrel, osz, "blobs/%s", base) < (int)osz) ? 0 : -1;
    }

    if (blob_body_hash(tmppath, hash) != 0)
        return -1;
    dot = strrchr(base, '.');
    stemlen = (dot != NULL) ? (int)(dot - base) : (int)strlen(base);
    for (seq = 0; seq < 10000; seq++) {
        int k;
        if (seq == 0)
            k = snprintf(cand, sizeof cand, "blobs/%.*s~%s%s", stemlen, base, hash,
                         dot ? dot : "");
        else                                        /* a hash collision: local, rare */
            k = snprintf(cand, sizeof cand, "blobs/%.*s~%s-%d%s", stemlen, base, hash,
                         seq, dot ? dot : "");
        if (k >= (int)sizeof cand)
            return -1;
        /* cand is "blobs/" + base's stem + a hex hash: still one segment. */
        if (snprintf(target, sizeof target, "%s/%s", dir, cand) >= (int)sizeof target)
            return -1;
        if (access(target, F_OK) != 0) {
            if (rename(tmppath, target) != 0)
                return -1;
            return (snprintf(outrel, osz, "%s", cand) < (int)osz) ? 0 : -1;
        }
        if (files_equal(target, tmppath)) {         /* already here under that name */
            unlink(tmppath);
            return (snprintf(outrel, osz, "%s", cand) < (int)osz) ? 0 : -1;
        }
    }
    return -1;
}

/* The arriving-name -> local-name map an import builds while placing bodies, and
 * applies ONCE to each record value. Applying it per map entry over the whole
 * text instead was how a value could be rewritten twice (X -> X-1 -> X-1-1),
 * leaving records pointing at the wrong body. */
int ais_blobmap_add(ais_blobmap *m, const char *from, const char *to)
{
    if (m == NULL || from == NULL || to == NULL)
        return -1;
    if (m->n == m->cap) {
        int cap = (m->cap == 0) ? 8 : m->cap * 2;
        char **f = realloc(m->from, (size_t)cap * sizeof *f);
        char **t = realloc(m->to, (size_t)cap * sizeof *t);
        if (f != NULL) m->from = f;
        if (t != NULL) m->to = t;
        if (f == NULL || t == NULL)
            return -1;
        m->cap = cap;
    }
    m->from[m->n] = strdup(from);
    m->to[m->n] = strdup(to);
    if (m->from[m->n] == NULL || m->to[m->n] == NULL) {
        free(m->from[m->n]); free(m->to[m->n]);
        return -1;
    }
    m->n++;
    return 0;
}

const char *ais_blobmap_get(const ais_blobmap *m, const char *from)
{
    int i;
    if (m == NULL || from == NULL)
        return NULL;
    for (i = 0; i < m->n; i++)
        if (strcmp(m->from[i], from) == 0)
            return m->to[i];
    return NULL;
}

void ais_blobmap_free(ais_blobmap *m)
{
    int i;
    if (m == NULL)
        return;
    for (i = 0; i < m->n; i++) { free(m->from[i]); free(m->to[i]); }
    free(m->from); free(m->to);
    m->from = NULL; m->to = NULL; m->n = m->cap = 0;
}

int ais_doc_blobname(const ais *a, char *relval, size_t rvsz,
                     char *blobpath, size_t bpsz)
{
    return ais_doc_blobname_ext(a, "txt", relval, rvsz, blobpath, bpsz);
}

/* The blobs/ test on a bare dir, so ais_doc_discard can serve a value callback
 * that carries the dir rather than the handle. */
static int doc_blob_path(const char *dir, const char *value, char *path, size_t psz)
{
    int n;
    if (dir == NULL || value == NULL
        || !ais_blob_rel_ok(value))            /* our out-of-line store, inside the index */
        return 0;
    n = snprintf(path, psz, "%s/%s", dir, value);
    return (n > 0 && (size_t)n < psz) ? 1 : 0;
}

int ais_doc_is_blob(const ais *a, const char *value, char *path, size_t psz)
{
    return (a != NULL) ? doc_blob_path(a->dir, value, path, psz) : 0;
}

void ais_doc_discard(const char *index_dir, const char *value)
{
    char path[AIS_PATH_MAX];

    /* Encrypted first: its marker is not a blobs/ path, and it carries its own
     * promise (zero-filled, then unlinked). */
    secret_shred_blob(index_dir, value);
    if (doc_blob_path(index_dir, value, path, sizeof path) && !secret_is_cipher_name(value))
        remove(path);
    /* Each form takes its own kind of file only: an imported "aisc:@blobs/X" or
     * "blobs/X" can name the file of a record of the other kind. */
    /* Anything else is a reference to a file this index did not create. Nothing
     * happens to it, ever. */
}

void ais_doc_discard_cb(const char *value, void *index_dir)
{
    ais_doc_discard((const char *)index_dir, value);
}

long ais_doc_display(const ais *a, const char *value, char *out, size_t outsz)
{
    char path[AIS_PATH_MAX];
    FILE *f;
    size_t cap, got;

    if (out == NULL || outsz == 0)
        return -1;
    out[0] = '\0';
    if (!ais_doc_is_blob(a, value, path, sizeof path)) {
        if (value != NULL)                 /* inline text / URL / secret: verbatim */
            snprintf(out, outsz, "%s", value);
        return -1;
    }
    f = ais_blob_fopen(path, 0);
    if (f == NULL) {                       /* absent (e.g. not synced here) */
        snprintf(out, outsz, "%s", value); /* fall back to the path; viewer badges it */
        return -1;
    }
    /* leave room for a NUL and, if truncated, a 3-byte "…" (U+2026) marker */
    cap = outsz > 4 ? outsz - 4 : 0;
    got = fread(out, 1, cap, f);
    if (got == cap && cap > 0) {           /* more remained? probe one byte */
        char probe;
        if (fread(&probe, 1, 1, f) == 1) {
            /* cut on a character: drop a UTF-8 sequence the cap split, which
             * a strict decoder (Dart's) refuses for the whole text */
            size_t i = got, need;
            while (i > 0 && got - i < 3 && ((unsigned char)out[i - 1] & 0xC0) == 0x80)
                i--;
            if (i > 0 && (unsigned char)out[i - 1] >= 0xC0) {
                unsigned char lead = (unsigned char)out[i - 1];
                need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
                if (got - (i - 1) < need)
                    got = i - 1;
            }
            memcpy(out + got, "\xE2\x80\xA6", 3);
            got += 3;
        }
    }
    fclose(f);
    out[got] = '\0';
    return (long)got;
}

/* Mint a fresh blob and write CONTENT into it; fills RELVAL and BLOBPATH.
 * Every failure removes the file it just made: a blob no record points at is
 * the user's document left on disk with nothing able to recall or delete it.
 * feed.c does the same for the encrypted twin. */
static int blob_write_new(const ais *a, const char *content, size_t len,
                          char *relval, size_t rvsz, char *blobpath, size_t bpsz)
{
    FILE *bf;

    if (ais_doc_blobname(a, relval, rvsz, blobpath, bpsz) != 0)
        return -1;
    bf = fopen(blobpath, "w");
    if (bf == NULL)
        return -1;
    if (len > 0 && fwrite(content, 1, len, bf) != len) {
        fclose(bf);
        remove(blobpath);
        return -1;
    }
    if (fclose(bf) != 0) {
        remove(blobpath);
        return -1;
    }
    return 0;
}

long ais_doc_put(ais *a, const char *keys, const char *content, size_t len)
{
    char blobpath[AIS_PATH_MAX], relval[AIS_PATH_MAX];

    if (a == NULL || keys == NULL || content == NULL)
        return -1;
    if (blob_write_new(a, content, len, relval, sizeof relval,
                       blobpath, sizeof blobpath) != 0)
        return -1;

    {
        long id = ais_put(a, keys, relval);   /* store only the path */
        if (id < 0 && id != -4)               /* -4: the line is in and names the blob */
            remove(blobpath);
        return id;
    }
}

/* A newline is "interior" when real content follows it; a lone trailing
 * newline (or trailing blanks) does not make a one-line paste multi-line. */
static int has_interior_newline(const char *s)
{
    const char *nl = strchr(s, '\n');

    if (nl == NULL)
        return 0;
    for (nl++; *nl != '\0'; nl++)
        if (*nl != '\n' && *nl != '\r' && *nl != ' ' && *nl != '\t')
            return 1;
    return 0;
}

/* The longest single line stored INLINE. Beyond it the value goes out-of-line:
 * the store line must also carry id|ts|keys| and the wire frame its overhead
 * (AIS_WIRE_FRAME_MAX), so a value pushed right up to AIS_LINE_MAX would be
 * accepted here and then refused, mutely, by the line writer. */
#define DOC_INLINE_MAX (AIS_LINE_MAX - AIS_WIRE_FRAME_MAX)

long ais_put_value(ais *a, const char *keys, const char *value)
{
    char line[AIS_LINE_MAX];
    size_t n;

    if (a == NULL || keys == NULL || value == NULL)
        return -1;

    /* Multi-line: keep it whole in a blob, preserving the line breaks. */
    if (has_interior_newline(value))
        return ais_doc_put(a, keys, value, strlen(value));

    /* Single line: trim a trailing newline/blank so the store stays one clean
     * line per record. An over-long single line cannot be a store line, so it
     * falls back to a blob rather than being truncated. */
    n = strlen(value);
    while (n > 0 && (value[n - 1] == '\n' || value[n - 1] == '\r' ||
                     value[n - 1] == ' '  || value[n - 1] == '\t'))
        n--;
    if (n == 0)
        return -1;                         /* nothing to store */
    if (n > DOC_INLINE_MAX)
        return ais_doc_put(a, keys, value, strlen(value));
    memcpy(line, value, n);
    line[n] = '\0';
    return ais_put(a, keys, line);
}

int ais_set_value_text(ais *a, long id, const char *old_value, const char *text,
                       char *newval, size_t nvsz)
{
    char line[AIS_LINE_MAX];
    size_t n;

    if (newval != NULL && nvsz > 0)
        newval[0] = '\0';
    if (a == NULL || old_value == NULL || text == NULL)
        return -1;

    if (!has_interior_newline(text)) {
        n = strlen(text);
        while (n > 0 && (text[n - 1] == '\n' || text[n - 1] == '\r' ||
                         text[n - 1] == ' '  || text[n - 1] == '\t'))
            n--;
        if (n == 0)
            return -1;                     /* nothing to store */
        if (n <= DOC_INLINE_MAX) {
            int rc;
            if (secret_is_marked(text))
                return -1;                 /* typed text would read as a locked note */
            memcpy(line, text, n);
            line[n] = '\0';
            rc = ais_set_value(a, id, old_value, line);
            if (rc == 0 && newval != NULL)
                snprintf(newval, nvsz, "%s", line);
            return rc;
        }
        /* an over-long single line cannot be a store line: keep it whole in a
         * blob, as ais_put_value does */
    }
    {
        char blobpath[AIS_PATH_MAX], relval[AIS_PATH_MAX];
        int rc;

        if (blob_write_new(a, text, strlen(text), relval, sizeof relval,
                           blobpath, sizeof blobpath) != 0)
            return -1;
        rc = ais_set_value(a, id, old_value, relval);
        if (rc != 0)
            remove(blobpath);              /* a refused edit leaves no orphan */
        else if (newval != NULL)
            snprintf(newval, nvsz, "%s", relval);
        return rc;
    }
}

int ais_set_value_locked(ais *a, long id, const char *old_value, const char *text,
                         const char *passphrase, char *newval, size_t nvsz)
{
    char buf[AIS_SECRET_INLINE_BUF];       /* the old text, then the new marker */
    const unsigned char *pw = (const unsigned char *)passphrase;
    long n;
    int rc;

    if (newval != NULL && nvsz > 0)
        newval[0] = '\0';
    if (a == NULL || old_value == NULL || text == NULL || passphrase == NULL)
        return -1;
    if (text[strspn(text, " \t\r\n")] == '\0' || strlen(text) > AIS_SECRET_INLINE_MAX)
        return -1;

    /* Checked before sealing: a mistyped password would lock the note for good. */
    n = secret_decrypt(old_value, pw, strlen(passphrase), (unsigned char *)buf, sizeof buf);
    rc = n >= 0 && !ais_doc_text_ok(buf, (size_t)n);
    secret_wipe(buf, sizeof buf);
    if (n < 0)
        return -5;
    if (rc)
        return -1;                         /* not UTF-8: the editor held replacement characters */
    if (secret_encrypt((const unsigned char *)text, strlen(text), pw, strlen(passphrase),
                       buf, sizeof buf) < 0)
        return -1;
    rc = ais_set_value(a, id, old_value, buf);
    if (rc == 0 && newval != NULL)
        snprintf(newval, nvsz, "%s", buf);
    return rc;
}

int ais_doc_text_ok(const char *s, size_t len)
{
    size_t i = 0;

    if (s == NULL || memchr(s, '\0', len) != NULL)
        return 0;
    while (i < len) {                      /* strict UTF-8, no surrogates */
        unsigned char c = (unsigned char)s[i];
        size_t k, follow;
        unsigned long cp;
        if (c < 0x80) { i++; continue; }
        if      ((c & 0xE0) == 0xC0) { follow = 1; cp = c & 0x1FUL; }
        else if ((c & 0xF0) == 0xE0) { follow = 2; cp = c & 0x0FUL; }
        else if ((c & 0xF8) == 0xF0) { follow = 3; cp = c & 0x07UL; }
        else return 0;
        if (i + follow >= len)
            return 0;
        for (k = 1; k <= follow; k++) {
            unsigned char f = (unsigned char)s[i + k];
            if ((f & 0xC0) != 0x80)
                return 0;
            cp = (cp << 6) | (f & 0x3FUL);
        }
        if (cp > 0x10FFFFUL || (cp >= 0xD800UL && cp <= 0xDFFFUL) ||
            (follow == 1 && cp < 0x80) || (follow == 2 && cp < 0x800) ||
            (follow == 3 && cp < 0x10000UL))
            return 0;                      /* overlong / out of range */
        i += follow + 1;
    }
    return 1;
}

char *ais_doc_read(const ais *a, const char *value, size_t *len)
{
    char path[AIS_PATH_MAX];
    FILE *f;
    long sz;
    char *buf;

    if (len != NULL)
        *len = 0;
    if (!ais_doc_is_blob(a, value, path, sizeof path))
        return NULL;
    f = ais_blob_fopen(path, 0);
    if (f == NULL)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) < 0 ||
        fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    buf = malloc((size_t)sz + 1);
    if (buf == NULL) {
        fclose(f);
        return NULL;
    }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        fclose(f);
        free(buf);
        return NULL;
    }
    fclose(f);
    buf[sz] = '\0';
    if (len != NULL)
        *len = (size_t)sz;
    return buf;
}

/* ---- ais_doc_copies: the pre-0.3.20 clash duplicates ---------------------- */

struct doc_copy { long id; char *rel; char *stem; char hash[17]; };
struct doc_copies { const ais *a; struct doc_copy *v; int n, cap; int err; };

/* "blobs/2026-08-21-181500-1-1.txt" -> "2026-08-21-181500": the extension goes,
 * then every trailing "-N" the free-name loop or the old import rename added. */
static char *doc_stem(const char *rel)
{
    char *stem = strdup(rel + 6), *dot, *dash;
    if (stem == NULL)
        return NULL;
    dot = strrchr(stem, '.');
    if (dot != NULL)
        *dot = '\0';
    for (;;) {
        size_t i;
        dash = strrchr(stem, '-');
        if (dash == NULL || dash[1] == '\0')
            break;
        for (i = 1; dash[i] != '\0'; i++)
            if (dash[i] < '0' || dash[i] > '9')
                return stem;
        *dash = '\0';
    }
    return stem;
}

static int doc_copies_cb(long id, const char *ts, const char *keys, const char *value, void *vp)
{
    struct doc_copies *C = vp;
    char path[AIS_PATH_MAX];
    const char *base, *dot;
    struct doc_copy *e;
    (void)ts; (void)keys;

    if (!doc_blob_path(C->a->dir, value, path, sizeof path))
        return 0;
    base = value + 6;
    if (strchr(base, '~') != NULL)
        return 0;                              /* minted unique: never a clash */
    dot = strrchr(base, '.');
    if (dot == NULL || strcmp(dot, ".txt") != 0)
        return 0;                              /* an encrypted body never matches */
    if (tomb_contains(C->a, id) != 0 || multi_contains(C->a, id) == 1)
        return 0;
    if (C->n == C->cap) {
        int cap = C->cap ? C->cap * 2 : 64;
        struct doc_copy *nv = realloc(C->v, (size_t)cap * sizeof *nv);
        if (nv == NULL) { C->err = 1; return -1; }
        C->v = nv;
        C->cap = cap;
    }
    e = &C->v[C->n];
    e->id = id;
    e->rel = strdup(value);
    e->stem = doc_stem(value);
    if (e->rel == NULL || e->stem == NULL || blob_body_hash(path, e->hash) != 0) {
        free(e->rel); free(e->stem);           /* unreadable: not a candidate */
        return 0;
    }
    C->n++;
    return 0;
}

/* Same stem, same body, then the one to keep first: shortest name, lowest id. */
static int doc_copy_cmp(const void *pa, const void *pb)
{
    const struct doc_copy *a = pa, *b = pb;
    int c = strcmp(a->stem, b->stem);
    size_t la, lb;
    if (c != 0) return c;
    c = strcmp(a->hash, b->hash);
    if (c != 0) return c;
    la = strlen(a->rel); lb = strlen(b->rel);
    if (la != lb) return la < lb ? -1 : 1;
    return (a->id < b->id) ? -1 : (a->id > b->id);
}

long ais_doc_copies(ais *a, ais_doc_copy_cb cb, void *ctx)
{
    struct doc_copies C;
    long reported = 0;
    int i, k;

    if (a == NULL || cb == NULL)
        return -1;
    memset(&C, 0, sizeof C);
    C.a = a;
    if (store_each_record(a, doc_copies_cb, &C) < 0 || C.err) {
        reported = -1;
        goto out;
    }
    qsort(C.v, (size_t)C.n, sizeof *C.v, doc_copy_cmp);
    for (i = 0; i < C.n; i = k) {
        char keep[AIS_PATH_MAX];
        for (k = i + 1; k < C.n; k++) {
            char copy[AIS_PATH_MAX];
            if (strcmp(C.v[k].stem, C.v[i].stem) != 0 ||
                strcmp(C.v[k].hash, C.v[i].hash) != 0)
                break;
            /* the hash groups; the bytes decide */
            if (!doc_blob_path(a->dir, C.v[i].rel, keep, sizeof keep) ||
                !doc_blob_path(a->dir, C.v[k].rel, copy, sizeof copy) ||
                !files_equal(keep, copy))
                continue;
            if (cb(C.v[i].id, C.v[i].rel, C.v[k].id, C.v[k].rel, ctx) != 0) {
                reported = -1;
                goto out;
            }
            reported++;
        }
    }
out:
    for (i = 0; i < C.n; i++) { free(C.v[i].rel); free(C.v[i].stem); }
    free(C.v);
    return reported;
}
