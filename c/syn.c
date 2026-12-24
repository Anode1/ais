/* syn.c -- synonyms: the statements, and the groups they make. See syn.h.
 *
 * A pair holds while it is later than the last time either of its tags left a group.
 * So every line is a "latest time" and nothing else, and devices that heard the same
 * lines in any order, once or often, have the same groups. */
#include <errno.h>
#include <unistd.h>

#include "key.h"
#include "store.h"
#include "syn.h"
#include "win.h"          /* rename() -> MoveFileEx shim on native Windows; empty on POSIX */

/* "ts|x|y\n" with two tags of the longest kind */
#define SYN_LINE_MAX (AIS_TS_MAX + 2 * (AIS_KEY_NAME_MAX + 1) + 8)

struct syn_line {
    char ts[AIS_TS_MAX];
    char x[AIS_KEY_MAX], y[AIS_KEY_MAX];    /* folded, x before y; y "": x left */
};

/* X and Y as a line names them. 0, or -1 when one is not one tag or they are the same. */
static int line_name(struct syn_line *l, const char *x, const char *y)
{
    char t[AIS_KEY_MAX];
    int c;

    l->y[0] = '\0';
    if (!key_is_one(x) || key_encode(x, l->x, sizeof l->x) != 0)
        return -1;
    if (y[0] == '\0')
        return 0;
    if (!key_is_one(y) || key_encode(y, l->y, sizeof l->y) != 0)
        return -1;
    c = strcmp(l->x, l->y);
    if (c > 0) {
        memcpy(t, l->x, sizeof t);
        memcpy(l->x, l->y, sizeof t);
        memcpy(l->y, t, sizeof t);
    }
    return (c == 0) ? -1 : 0;
}

static int line_time(struct syn_line *l, const char *ts)
{
    if (!store_looks_like_ts(ts) || strlen(ts) >= sizeof l->ts || strchr(ts, '|') != NULL)
        return -1;
    strcpy(l->ts, ts);
    return 0;
}

/* LINE as a statement, or -1 when it is none: a person may edit the file. */
static int line_parse(const char *line, struct syn_line *l)
{
    char buf[SYN_LINE_MAX], *x, *y;

    snprintf(buf, sizeof buf, "%.*s", (int)strcspn(line, "\r\n"), line);
    if ((x = strchr(buf, '|')) == NULL || (y = strchr(x + 1, '|')) == NULL)
        return -1;
    *x++ = *y++ = '\0';
    return (line_time(l, buf) != 0) ? -1 : line_name(l, x, y);
}

/* The next statement of FP: 1, or 0 at the end. */
static int line_next(FILE *fp, struct syn_line *l)
{
    char line[SYN_LINE_MAX];

    while (store_side_gets(line, sizeof line, fp) != NULL)
        if (line_parse(line, l) == 0)
            return 1;
    return 0;
}

static int line_cmp(const struct syn_line *p, const struct syn_line *q)
{
    int c = strcmp(p->x, q->x);
    return (c != 0) ? c : strcmp(p->y, q->y);
}

static int syn_path(const ais *a, const char *name, char *out, size_t outsz)
{
    return (snprintf(out, outsz, "%s/%s", a->dir, name) < (int)outsz) ? 0 : -1;
}

/* The file into FP, NULL when there is none. 0, or -1 when it cannot be read. */
static int syn_open(const ais *a, FILE **fp)
{
    char path[AIS_PATH_MAX];

    *fp = NULL;
    if (syn_path(a, "synonyms", path, sizeof path) != 0)
        return -1;
    *fp = fopen(path, "r");
    return (*fp != NULL || errno == ENOENT) ? 0 : -1;
}

/* Does the pair P of FP hold? FP stays where it is. */
static int pair_holds(FILE *fp, const struct syn_line *p)
{
    char line[SYN_LINE_MAX];
    struct syn_line l;
    long at = ftell(fp);
    int holds = 1;

    rewind(fp);
    while (holds && store_side_gets(line, sizeof line, fp) != NULL) {
        size_t n = strcspn(line, "\r\n");
        if (n > 0 && line[n - 1] == '|' && line_parse(line, &l) == 0)      /* "ts|x|" */
            holds = strcmp(l.ts, p->ts) < 0 ||
                    (strcmp(l.x, p->x) != 0 && strcmp(l.x, p->y) != 0);
    }
    fseek(fp, at, SEEK_SET);
    return holds;
}

int syn_has(const syn_group *g, const char *enc)
{
    int i;

    for (i = 0; i < g->n; i++)
        if (strcmp(syn_key(g, i), enc) == 0)
            return 1;
    return 0;
}

/* 1, or 0 when the group is full. */
static int group_add(syn_group *g, const char *enc)
{
    size_t n = strlen(enc) + 1;

    if (g->n == AIS_SYN_READ || (size_t)g->used + n > sizeof g->pool)
        return 0;
    memcpy(g->pool + g->used, enc, n);
    g->at[g->n++] = (short)g->used;
    g->used += (int)n;
    return 1;
}

/* Every tag the pairs connect to KEY, without passing through WITHOUT (may be NULL).
 * One pass over the file for each step away the farthest one is. */
static int group_walk(const ais *a, const char *key, const char *without, syn_group *g)
{
    char enc[AIS_KEY_MAX];
    struct syn_line l;
    FILE *fp;
    int grew;

    g->n = g->used = 0;
    if (key_encode(key, enc, sizeof enc) != 0 || strlen(enc) > AIS_KEY_NAME_MAX)
        return 0;
    group_add(g, enc);
    if (syn_open(a, &fp) != 0)
        return -1;
    if (fp == NULL)
        return 0;
    do {
        grew = 0;
        rewind(fp);
        while (line_next(fp, &l)) {
            int hx = syn_has(g, l.x);
            if (l.y[0] == '\0' || hx == syn_has(g, l.y) ||
                (without != NULL && (strcmp(l.x, without) == 0 || strcmp(l.y, without) == 0)))
                continue;
            if (pair_holds(fp, &l) && group_add(g, hx ? l.y : l.x))
                grew = 1;
        }
    } while (grew);
    fclose(fp);
    return 0;
}

int syn_of(const ais *a, const char *key, syn_group *g)
{
    return group_walk(a, key, NULL, g);
}

static void line_print(FILE *out, const char *prefix, const struct syn_line *l)
{
    fprintf(out, "%s%s|%s|%s\n", prefix, l->ts, l->x, l->y);
}

int syn_put(const ais *a, const char *ts, const char *x, const char *y)
{
    char path[AIS_PATH_MAX], tmp[AIS_PATH_MAX], line[SYN_LINE_MAX];
    struct syn_line new, l;
    FILE *in, *out;
    int known = 0, put = 0;

    if (line_name(&new, x, y) != 0 || line_time(&new, ts) != 0 ||
        syn_path(a, "synonyms", path, sizeof path) != 0 ||
        syn_path(a, "synonyms.tmp", tmp, sizeof tmp) != 0 || syn_open(a, &in) != 0)
        return -1;
    while (in != NULL && !known && line_next(in, &l))
        known = (line_cmp(&l, &new) == 0 && strcmp(l.ts, new.ts) >= 0);
    out = known ? NULL : fopen(tmp, "w");
    if (out == NULL) {
        if (in != NULL) fclose(in);
        return known ? 0 : -1;
    }
    if (in != NULL)
        rewind(in);
    while (in != NULL && store_side_gets(line, sizeof line, in) != NULL) {
        int c = (line_parse(line, &l) == 0) ? line_cmp(&l, &new) : -1;
        if (c >= 0 && !put) {
            line_print(out, "", &new);
            put = 1;
        }
        if (c != 0)
            fputs(line, out);
    }
    if (!put)
        line_print(out, "", &new);
    if (in != NULL) fclose(in);
    if (store_side_close(out) != 0 || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 1;
}

int syn_merge(ais *a, const char *line)
{
    struct syn_line l;
    int rc;

    if (line_parse(line, &l) != 0)
        return -2;
    if (store_wlock(a) != 0)
        return -1;
    rc = syn_put(a, l.ts, l.x, l.y);
    store_wunlock(a);
    return rc;
}

int syn_export(const ais *a, FILE *out, const char *prefix)
{
    struct syn_line l;
    FILE *fp;

    if (syn_open(a, &fp) != 0)
        return -1;
    if (fp == NULL)
        return 0;
    while (line_next(fp, &l))
        line_print(out, prefix, &l);
    fclose(fp);
    return 0;
}

/* The time of the pair NEW, made here: now, or a second past the last time either tag
 * left a group when a clock ahead of ours wrote that. */
static int pair_time(const ais *a, struct syn_line *new)
{
    struct syn_line l;
    FILE *fp;
    int rc = 0;

    if (store_now(new->ts, sizeof new->ts) != 0 || syn_open(a, &fp) != 0)
        return -1;
    while (rc == 0 && fp != NULL && line_next(fp, &l))
        if (l.y[0] == '\0' && strcmp(l.ts, new->ts) >= 0 &&
            (strcmp(l.x, new->x) == 0 || strcmp(l.x, new->y) == 0))
            rc = store_ts_next_second(l.ts, new->ts, sizeof new->ts);
    if (fp != NULL) fclose(fp);
    return rc;
}

int ais_synonym_add(ais *a, const char *key, const char *other)
{
    struct syn_line new;
    syn_group g, h;
    int rc = -1;

    if (key == NULL || other == NULL || other[0] == '\0' || line_name(&new, key, other) != 0)
        return -3;
    if (store_wlock(a) != 0)
        return -1;
    if (syn_of(a, new.x, &g) == 0 && syn_of(a, new.y, &h) == 0) {
        if (!syn_has(&g, new.y) && g.n + h.n > AIS_SYN_MAX)
            rc = -2;
        else if (pair_time(a, &new) == 0 && syn_put(a, new.ts, new.x, new.y) >= 0)
            rc = 0;
    }
    store_wunlock(a);
    return rc;
}

int ais_synonym_del(ais *a, const char *key)
{
    char enc[AIS_KEY_MAX], left[AIS_TS_MAX], since[AIS_SYN_READ][AIS_TS_MAX];
    struct syn_line l;
    syn_group to, g;            /* the tags KEY has a pair with, SINCE when */
    FILE *fp;
    int i, rc = 0;

    if (key == NULL || key_encode(key, enc, sizeof enc) != 0)
        return -1;
    if (store_wlock(a) != 0)
        return -1;
    to.n = to.used = 0;
    if (store_now(left, sizeof left) != 0 || syn_open(a, &fp) != 0)
        rc = -1;
    while (rc == 0 && fp != NULL && line_next(fp, &l)) {
        int isx = (strcmp(l.x, enc) == 0);
        if (l.y[0] == '\0' || (!isx && strcmp(l.y, enc) != 0) || !pair_holds(fp, &l))
            continue;
        if (group_add(&to, isx ? l.y : l.x))
            strcpy(since[to.n - 1], l.ts);
        if (strcmp(l.ts, left) > 0)              /* a clock ahead of ours */
            strcpy(left, l.ts);
    }
    if (rc == 0 && fp != NULL)
        fclose(fp);
    /* The others stay one group, which some may have been only through KEY. The pair
     * that says so is as old as what it replaces: it is no news to outrank a removal
     * made on another device meanwhile. */
    for (i = 1; i < to.n && rc == 0; i++) {
        const char *ts = (strcmp(since[i], since[0]) > 0) ? since[i] : since[0];
        rc = group_walk(a, syn_key(&to, 0), enc, &g);
        if (rc == 0 && !syn_has(&g, syn_key(&to, i)) &&
            syn_put(a, ts, syn_key(&to, 0), syn_key(&to, i)) < 0)
            rc = -1;
    }
    if (rc == 0)
        rc = (to.n == 0) ? 1 : (syn_put(a, left, enc, "") < 0) ? -1 : 0;
    store_wunlock(a);
    return rc;
}

/* Alphabetical, so that a group reads the same from every tag of it. */
static void group_sort(syn_group *g)
{
    int i, j;

    for (i = 1; i < g->n; i++) {
        short t = g->at[i];
        for (j = i; j > 0 && strcmp(syn_key(g, j - 1), g->pool + t) > 0; j--)
            g->at[j] = g->at[j - 1];
        g->at[j] = t;
    }
}

int ais_synonyms(ais *a, ais_key_cb cb, void *ctx)
{
    char prev[AIS_KEY_MAX] = "";
    struct syn_line l;
    syn_group g;
    char out[sizeof g.pool];
    FILE *fp;
    int i, rc = 0;

    if (syn_open(a, &fp) != 0)
        return -1;
    if (fp == NULL)
        return 0;
    /* The first tag of a group is the first of some pair, and the pairs are sorted. */
    while (rc == 0 && line_next(fp, &l)) {
        size_t n = 0;
        if (l.y[0] == '\0' || strcmp(l.x, prev) == 0 || !pair_holds(fp, &l))
            continue;
        strcpy(prev, l.x);
        if (syn_of(a, l.x, &g) != 0) {
            rc = -1;
            break;
        }
        group_sort(&g);
        if (strcmp(syn_key(&g, 0), l.x) != 0)
            continue;
        for (i = 0; i < g.n; i++)
            n += (size_t)snprintf(out + n, sizeof out - n, "%s%s", i ? " " : "", syn_key(&g, i));
        rc = cb(out, ctx);
    }
    fclose(fp);
    return rc;
}
