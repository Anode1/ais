/* post.c -- per-key posting lists. See post.h. Uses key.c for placement. */
#define _DEFAULT_SOURCE      /* mkdir */
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "common.h"
#include "key.h"
#include "post.h"
#include "store.h"       /* store_side_gets, store_side_append */
#include "win.h"          /* mkdir shim on native Windows; empty on POSIX */

/* mkdir PATH, tolerating an existing directory. Returns 0, or -1 on error. */
static int post_mkdir(const char *path)
{
    if (mkdir(path, 0777) != 0 && errno != EEXIST)
        return -1;
    return 0;
}

/* Build idx/<p>/<ENC> for an encoded key into OUT, creating idx/ and idx/<p>/ when
 * MAKE is nonzero. The name is the platform's (key_fsname): on Windows a
 * colon in a key is not a colon on disk. Returns 0, -1 on error, 1 to skip it. */
static int post_enc_path(const ais *a, const char *enc, int make,
                         char *out, size_t outsz)
{
    char fs[AIS_KEY_MAX * 3];   /* Windows: a reserved byte takes three */
    char pre[AIS_PREFIX_MAX];
    char dir[AIS_PATH_MAX];
    int n;

    if (key_fsname(enc, fs, sizeof(fs)) != 0)
        return -1;
    if (key_prefix(fs, pre, sizeof(pre)) != 0)
        return 1;

    n = snprintf(dir, sizeof(dir), "%s/idx", a->dir);
    if (n < 0 || (size_t)n >= sizeof(dir))
        return -1;
    if (make && post_mkdir(dir) != 0)
        return -1;

    n = snprintf(dir, sizeof(dir), "%s/idx/%s", a->dir, pre);
    if (n < 0 || (size_t)n >= sizeof(dir))
        return -1;
    if (make && post_mkdir(dir) != 0)
        return -1;

    n = snprintf(out, outsz, "%s/idx/%s/%s", a->dir, pre, fs);
    if (n < 0 || (size_t)n >= outsz)
        return -1;
    return 0;
}

/* The same for a (raw) KEY; 1 if it encodes empty. */
static int post_path(const ais *a, const char *key, int make, char *out, size_t outsz)
{
    char enc[AIS_KEY_MAX];

    if (key_encode(key, enc, sizeof(enc)) != 0)
        return 1;
    return post_enc_path(a, enc, make, out, outsz);
}

/* The one temporary file, written under the writer lock: a key may be as long as a
 * file name can be, and leaves no room for an ending. */
static int post_tmp(const ais *a, char *out, size_t outsz)
{
    return (snprintf(out, outsz, "%s/idx/.tmp", a->dir) < (int)outsz) ? 0 : -1;
}

int post_append(const ais *a, const char *key, long id)
{
    char path[AIS_PATH_MAX];
    FILE *fp;
    int rc;

    rc = post_path(a, key, 1, path, sizeof(path));
    if (rc != 0)
        return (rc > 0) ? 0 : -1;   /* empty key: nothing to file under */

    fp = store_side_append(path);
    if (fp == NULL)
        return -1;
    fprintf(fp, "%ld\n", id);
    if (store_side_close(fp) != 0)
        return -1;
    return 0;
}

int post_insert(const ais *a, const char *key, long id)
{
    char path[AIS_PATH_MAX];
    char tmp[AIS_PATH_MAX];
    char line[64];
    FILE *in, *out;
    long last = 0;
    int seen = 0, written = 0, rc;

    rc = post_path(a, key, 1, path, sizeof(path));
    if (rc != 0)
        return (rc > 0) ? 0 : -1;

    in = fopen(path, "r");
    if (in == NULL)
        return post_append(a, key, id);   /* no file yet -> plain append */

    /* peek: if every existing id is < ours, an append keeps it sorted */
    while (store_side_gets(line, sizeof(line), in) != NULL) {
        long v = atol(line);
        if (v == id) { fclose(in); return 0; }   /* already present */
        last = v;
        seen = 1;
    }
    if (!seen || id > last) {
        fclose(in);
        return post_append(a, key, id);
    }
    rewind(in);

    if (post_tmp(a, tmp, sizeof(tmp)) != 0) {
        fclose(in);
        return -1;
    }
    out = fopen(tmp, "w");
    if (out == NULL) {
        fclose(in);
        return -1;
    }
    while (store_side_gets(line, sizeof(line), in) != NULL) {
        long v = atol(line);
        if (!written && v > id) {
            fprintf(out, "%ld\n", id);
            written = 1;
        }
        if (v != id)
            fprintf(out, "%ld\n", v);
        else
            written = 1;   /* duplicate guard */
    }
    if (!written)
        fprintf(out, "%ld\n", id);
    fclose(in);
    if (store_side_close(out) != 0 || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

int post_remove(const ais *a, const char *key, long id)
{
    char path[AIS_PATH_MAX];
    char tmp[AIS_PATH_MAX];
    char line[64];
    FILE *in, *out;
    long kept = 0;
    int rc;

    rc = post_path(a, key, 0, path, sizeof(path));   /* no make: only removing */
    if (rc != 0)
        return (rc > 0) ? 0 : -1;

    in = fopen(path, "r");
    if (in == NULL)
        return 0;   /* no postings for this key -> nothing to remove */

    if (post_tmp(a, tmp, sizeof(tmp)) != 0) {
        fclose(in);
        return -1;
    }
    out = fopen(tmp, "w");
    if (out == NULL) {
        fclose(in);
        return -1;
    }
    while (store_side_gets(line, sizeof(line), in) != NULL) {
        long v = atol(line);
        if (v == id)
            continue;                /* drop this id */
        fprintf(out, "%ld\n", v);
        kept++;
    }
    fclose(in);
    if (store_side_close(out) != 0) {
        unlink(tmp);
        return -1;
    }
    if (kept == 0) {                 /* key now has no records: drop the file */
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

int post_open(const ais *a, const char *key, post_stream *s)
{
    char path[AIS_PATH_MAX];
    int rc;

    s->fp = NULL;
    s->head = 0;
    s->alive = 0;

    rc = post_path(a, key, 0, path, sizeof(path));
    if (rc < 0)
        return -1;
    if (rc > 0)
        return 0;   /* empty key -> empty stream */

    s->fp = fopen(path, "r");
    if (s->fp == NULL)
        return 0;   /* no postings for this key yet -> empty stream */

    return post_next(s);
}

int post_next(post_stream *s)
{
    char line[64];

    if (s->fp == NULL) {
        s->alive = 0;
        return 0;
    }
    if (store_side_gets(line, sizeof(line), s->fp) == NULL) {
        s->alive = 0;
        return 0;
    }
    s->head = atol(line);
    s->alive = 1;
    return 0;
}

void post_close(post_stream *s)
{
    if (s->fp != NULL) {
        fclose(s->fp);
        s->fp = NULL;
    }
    s->alive = 0;
}

/* Is the last component of PATH in its directory under exactly that name? A disk
 * that ignores case (macOS, Windows) answers stat() for any spelling of it. */
static int post_listed(const char *path)
{
    char dir[AIS_PATH_MAX];
    const char *name = strrchr(path, '/');
    struct dirent *e;
    DIR *d;
    int found = 0;

    if (name == NULL || (size_t)(name - path) >= sizeof(dir))
        return 0;
    memcpy(dir, path, (size_t)(name - path));
    dir[name - path] = '\0';
    d = opendir(dir);
    if (d == NULL)
        return 0;
    while (!found && (e = readdir(d)) != NULL)
        found = (strcmp(e->d_name, name + 1) == 0);
    closedir(d);
    return found;
}

/* Move the posting at FROM to the one ENC names now, merging the two ascending
 * lists when that one exists. FROM goes last, so a kill leaves an id in both. 1, or 0
 * where the disk ignores case and keeps the old name (Linux): ENC opens it as it is.
 * -1 on error. */
static int post_refile(const ais *a, const char *from, const char *enc)
{
    char to[AIS_PATH_MAX], tmp[AIS_PATH_MAX], lx[64], ly[64];
    char *x, *y;
    FILE *fx, *fy, *out;

    if (post_enc_path(a, enc, 1, to, sizeof(to)) != 0)
        return -1;
    if (!post_listed(to))
        return (rename(from, to) == 0) ? post_listed(to) : -1;
    if (post_tmp(a, tmp, sizeof(tmp)) != 0)
        return -1;
    fx = fopen(from, "r");
    fy = fopen(to, "r");
    out = (fx != NULL && fy != NULL) ? fopen(tmp, "w") : NULL;
    if (out == NULL) {
        if (fx != NULL) fclose(fx);
        if (fy != NULL) fclose(fy);
        return -1;
    }
    x = store_side_gets(lx, sizeof(lx), fx);
    y = store_side_gets(ly, sizeof(ly), fy);
    while (x != NULL || y != NULL) {
        long vx = (x != NULL) ? atol(lx) : 0, vy = (y != NULL) ? atol(ly) : 0;
        int takex = (x != NULL && (y == NULL || vx <= vy));
        int takey = (y != NULL && (x == NULL || vy <= vx));

        fprintf(out, "%ld\n", takex ? vx : vy);
        if (takex) x = store_side_gets(lx, sizeof(lx), fx);
        if (takey) y = store_side_gets(ly, sizeof(ly), fy);
    }
    fclose(fx);
    fclose(fy);
    if (store_side_close(out) != 0 || rename(tmp, to) != 0) {
        unlink(tmp);
        return -1;
    }
    return (unlink(from) == 0) ? 1 : -1;
}

/* The key a file or shard name NAME holds, folded into ENC; 1 if NAME is not that
 * already, 0 if it is, or is no key's. */
static int post_unfolded(const char *name, char *enc, size_t encsz)
{
    char key[AIS_KEY_MAX];

    return name[0] != '.' && key_fsdecode(name, key, sizeof(key)) == 0 &&
           key_encode(key, enc, encsz) == 0 && strcmp(enc, key) != 0;
}

int post_refold(const ais *a, int all, int dry)
{
    char idx[AIS_PATH_MAX], pdir[AIS_PATH_MAX], path[AIS_PATH_MAX];
    char enc[AIS_KEY_MAX], pre[AIS_KEY_MAX], fs[AIS_KEY_MAX * 3];
    struct dirent *pe, *ke;
    DIR *d, *pd;
    struct stat st;
    int moved, n, rc = 0;

    if (snprintf(idx, sizeof(idx), "%s/idx", a->dir) >= (int)sizeof(idx))
        return -1;
    do {                                 /* again: a listing that changes may skip a name */
        moved = 0;
        d = opendir(idx);
        if (d == NULL)
            return (errno == ENOENT) ? 0 : -1;
        while ((pe = readdir(d)) != NULL) {
            int capital = post_unfolded(pe->d_name, pre, sizeof(pre));

            if (pe->d_name[0] == '.' || (!all && !capital) ||
                (capital && (key_fsname(pre, fs, sizeof(fs)) != 0 ||
                             snprintf(path, sizeof(path), "%s/%s", idx, fs) >= (int)sizeof(path))))
                continue;
            if (dry) {
                /* a disk that ignores case finds its keys under this name too */
                if (stat(path, &st) == 0 && !post_listed(path))
                    continue;
                closedir(d);
                return 1;
            }
            if (snprintf(pdir, sizeof(pdir), "%s/%s", idx, pe->d_name) >= (int)sizeof(pdir) ||
                (pd = opendir(pdir)) == NULL)
                continue;                /* not a shard: stay local, as every walk does */
            while ((ke = readdir(pd)) != NULL) {
                if (!post_unfolded(ke->d_name, enc, sizeof(enc)))
                    continue;
                n = (snprintf(path, sizeof(path), "%s/%s", pdir, ke->d_name) < (int)sizeof(path))
                        ? post_refile(a, path, enc) : -1;
                if (n < 0)
                    rc = -1;                 /* the others are still moved */
                else
                    moved += n;
            }
            closedir(pd);
            /* Empty now, except where the disk ignores case: there it holds the
             * renamed files itself, and takes the small letter for a name. */
            if (capital && rmdir(pdir) != 0 &&
                snprintf(path, sizeof(path), "%s/%s", idx, fs) < (int)sizeof(path) &&
                !post_listed(path))
                rename(pdir, path);
        }
        closedir(d);
    } while (moved > 0);
    return rc;
}
