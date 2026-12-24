/* syn.c -- synonyms: the statements, and the groups they make. See syn.h.
 *
 * A group has an id, made when two tags are first joined. A tag is in it, a tag left it,
 * two groups are one: the file is a list of these and only grows, so devices that heard
 * the same ones, in any order, once or often, have the same groups. A tag comes back to a
 * group under the next number, and a leaving names the number it ends: it undoes what its
 * device had heard of. The time in front is when it was said and decides nothing: a
 * release that does not know a line of an export skips it only when it is dated (feed.c). */
#include <errno.h>

#include "due.h"
#include "key.h"
#include "store.h"
#include "syn.h"

/* "ts|=|tag|id|n|\n" with a tag of the longest kind */
#define SYN_NUM_MAX  999999
#define SYN_LINE_MAX (AIS_TS_MAX + AIS_KEY_NAME_MAX + SYN_ID + 16)
#define SYN_ID       17

struct syn_line {
    char ts[AIS_TS_MAX];
    char kind;                  /* '=' X is in ID, '-' it left, '~' ID and WITH are one */
    char x[AIS_KEY_MAX];        /* folded */
    char id[SYN_ID], with[SYN_ID];
    int  n;                     /* the times X had left ID before */
};

/* Groups that are one. A tag that leaves adds none, so few come near the limit: more
 * than it are read up to it. */
struct syn_ids {
    int  n;
    char id[512][SYN_ID];
};

/* The text up to the next bar of *P, which moves past it; "" when there is none. */
static const char *field(char **p)
{
    char *s = *p, *bar = strchr(s, '|');

    if (bar == NULL)
        return "";
    *bar = '\0';
    *p = bar + 1;
    return s;
}

/* A group's id off the line. 0, or -1. */
static int field_id(char **p, char id[SYN_ID])
{
    const char *s = field(p);

    if (strlen(s) != SYN_ID - 1 || strspn(s, "0123456789abcdef") != SYN_ID - 1)
        return -1;
    memcpy(id, s, SYN_ID);
    return 0;
}

/* LINE as a statement, or -1 when it is none: a person may edit the file. Each ends in
 * a bar, so one cut short is none. */
static int line_parse(const char *line, struct syn_line *l)
{
    char buf[SYN_LINE_MAX], *p = buf;
    const char *s;
    size_t n;

    snprintf(buf, sizeof buf, "%.*s", (int)strcspn(line, "\r\n"), line);
    s = field(&p);
    if (strlen(s) != 20 || !store_looks_like_ts(s))      /* a day is no stamp */
        return -1;
    memcpy(l->ts, s, 21);
    s = field(&p);
    if (s[0] == '\0' || s[1] != '\0' || strchr("=-~", s[0]) == NULL)
        return -1;
    l->kind = s[0];
    l->x[0] = l->with[0] = '\0';
    l->n = 0;
    if (l->kind == '~')
        return (field_id(&p, l->id) == 0 && field_id(&p, l->with) == 0 && *p == '\0') ? 0 : -1;
    s = field(&p);
    if (!key_is_one(s) || key_encode(s, l->x, sizeof l->x) != 0 || field_id(&p, l->id) != 0)
        return -1;
    s = field(&p);
    n = strspn(s, "0123456789");
    if (n == 0 || n > 6 || s[n] != '\0' || *p != '\0')
        return -1;
    l->n = atoi(s);
    return 0;
}

static void line_print(FILE *out, const char *prefix, const struct syn_line *l)
{
    if (l->kind == '~')
        fprintf(out, "%s%s|~|%s|%s|\n", prefix, l->ts, l->id, l->with);
    else
        fprintf(out, "%s%s|%c|%s|%s|%d|\n", prefix, l->ts, l->kind, l->x, l->id, l->n);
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

static int line_same(const struct syn_line *l, const struct syn_line *m)
{
    return l->n == m->n && strcmp(l->id, m->id) == 0 && strcmp(l->x, m->x) == 0 &&
           strcmp(l->with, m->with) == 0;
}

/* Does L, just read from FP, say that a tag is in a group it has not left since? */
static int line_in(FILE *fp, const struct syn_line *l)
{
    struct syn_line m;
    long at;
    int in = l->kind == '=';

    if (!in)
        return 0;
    at = ftell(fp);
    rewind(fp);
    while (in && line_next(fp, &m))
        in = m.kind != '-' || !line_same(l, &m);
    fseek(fp, at, SEEK_SET);
    return in;
}

static int syn_path(const ais *a, char *out, size_t outsz)
{
    return (snprintf(out, outsz, "%s/synonyms", a->dir) < (int)outsz) ? 0 : -1;
}

/* The file into FP, NULL when there is none. 0, or -1 when it cannot be read. */
static int syn_open(const ais *a, FILE **fp)
{
    char path[AIS_PATH_MAX];

    *fp = NULL;
    if (syn_path(a, path, sizeof path) != 0)
        return -1;
    *fp = fopen(path, "r");
    return (*fp != NULL || errno == ENOENT) ? 0 : -1;
}

/* Done with FP: RC, or -1 when it could not be read to its end. */
static int syn_close(FILE *fp, int rc)
{
    if (ferror(fp))
        rc = -1;
    fclose(fp);
    return rc;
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

static int ids_has(const struct syn_ids *ids, const char *id)
{
    int i;

    for (i = 0; i < ids->n; i++)
        if (strcmp(ids->id[i], id) == 0)
            return 1;
    return 0;
}

static int ids_add(struct syn_ids *ids, const char *id)
{
    if (ids->n == (int)(sizeof ids->id / sizeof ids->id[0]))
        return 0;
    memcpy(ids->id[ids->n++], id, SYN_ID);
    return 1;
}

/* Add to G and IDS every tag and group the file connects to those in them, but for the
 * tag BUT. One pass for each step away the farthest one is. */
static void group_walk(FILE *fp, syn_group *g, struct syn_ids *ids, const char *but)
{
    struct syn_line l;
    int grew;

    do {
        grew = 0;
        rewind(fp);
        while (line_next(fp, &l)) {
            int id = ids_has(ids, l.id), put;
            if (l.kind == '~') {
                if (id == ids_has(ids, l.with))
                    continue;
                put = ids_add(ids, id ? l.with : l.id);
            } else {
                if (id == syn_has(g, l.x) || strcmp(l.x, but) == 0 || !line_in(fp, &l))
                    continue;
                put = id ? group_add(g, l.x) : ids_add(ids, l.id);
            }
            if (!put)
                return;
            grew = 1;
        }
    } while (grew);
}

int syn_of(const ais *a, const char *key, syn_group *g)
{
    char enc[AIS_KEY_MAX];
    struct syn_ids ids;
    FILE *fp;

    g->n = g->used = ids.n = 0;
    if (key_encode(key, enc, sizeof enc) != 0 || strlen(enc) > AIS_KEY_NAME_MAX)
        return 0;
    group_add(g, enc);
    if (syn_open(a, &fp) != 0)
        return -1;
    if (fp == NULL)
        return 0;
    group_walk(fp, g, &ids, "");
    return syn_close(fp, 0);
}

/* The groups of the tag X that have another tag, into IDS. 0, or -1 on error. */
static int syn_ids_of(const ais *a, const char *x, struct syn_ids *ids)
{
    struct syn_line l;
    struct syn_ids all;
    syn_group g;
    FILE *fp;

    ids->n = 0;
    if (syn_open(a, &fp) != 0)
        return -1;
    if (fp == NULL)
        return 0;
    while (line_next(fp, &l)) {
        long at = ftell(fp);
        if (strcmp(l.x, x) != 0 || ids_has(ids, l.id) || !line_in(fp, &l))
            continue;
        g.n = g.used = all.n = 0;
        ids_add(&all, l.id);
        group_walk(fp, &g, &all, x);
        if (g.n > 0)
            ids_add(ids, l.id);
        fseek(fp, at, SEEK_SET);
    }
    return syn_close(fp, 0);
}

/* Add NEW to the file, whenever it was said. The caller has the writer lock. 1, 0 when
 * it is there, -1. */
static int line_put(const ais *a, const struct syn_line *new)
{
    char path[AIS_PATH_MAX];
    struct syn_line l;
    FILE *fp;
    int known = 0;

    if (syn_path(a, path, sizeof path) != 0 || syn_open(a, &fp) != 0)
        return -1;
    while (fp != NULL && !known && line_next(fp, &l))
        known = l.kind == new->kind && line_same(&l, new);
    if (fp != NULL && syn_close(fp, 0) != 0)
        return -1;
    if (known)
        return 0;
    if ((fp = store_side_append(path)) == NULL)
        return -1;
    line_print(fp, "", new);
    return (store_side_close(fp) == 0) ? 1 : -1;
}

int syn_merge(ais *a, const char *line)
{
    struct syn_line l;
    int rc;

    if (line_parse(line, &l) != 0)
        return -2;
    if (store_wlock(a) != 0)
        return -1;
    rc = line_put(a, &l);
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
    return syn_close(fp, 0);
}

/* Say that X is in the group ID. 0, or -1. */
static int say_in(const ais *a, const char *x, const char *id)
{
    struct syn_line l, new;
    FILE *fp;

    memset(&new, 0, sizeof new);
    new.kind = '=';
    snprintf(new.x, sizeof new.x, "%s", x);
    memcpy(new.id, id, SYN_ID);
    if (syn_open(a, &fp) != 0)
        return -1;
    while (fp != NULL && line_next(fp, &l))
        if (l.kind == '-' && l.n >= new.n && strcmp(l.x, x) == 0 && strcmp(l.id, id) == 0)
            new.n = l.n + 1;
    if ((fp != NULL && syn_close(fp, 0) != 0) || new.n > SYN_NUM_MAX ||
        store_now(new.ts, sizeof new.ts) != 0)
        return -1;
    return (line_put(a, &new) < 0) ? -1 : 0;
}

/* Say that X left a group it is in. 1, 0 when it is in none, -1. */
static int say_out(const ais *a, const char *x)
{
    struct syn_line l;
    FILE *fp;
    int in = 0;

    if (syn_open(a, &fp) != 0)
        return -1;
    while (fp != NULL && !in && line_next(fp, &l))
        in = strcmp(l.x, x) == 0 && line_in(fp, &l);
    if (fp != NULL && syn_close(fp, 0) != 0)
        return -1;
    l.kind = '-';
    return !in ? 0 : store_now(l.ts, sizeof l.ts) != 0 ? -1 : line_put(a, &l);
}

/* Say that two groups are one. */
static int say_one(const ais *a, const char *id, const char *with)
{
    struct syn_line new;

    memset(&new, 0, sizeof new);
    new.kind = '~';
    memcpy(new.id, id, SYN_ID);
    memcpy(new.with, with, SYN_ID);
    if (store_now(new.ts, sizeof new.ts) != 0)
        return -1;
    return (line_put(a, &new) < 0) ? -1 : 0;
}

/* X and Y have no synonym. The group that one of them is still in and the other has
 * left, or else a new one. */
static int say_pair(const ais *a, const char *x, const char *y)
{
    char id[SYN_ID], said[AIS_TS_MAX + 2 * AIS_KEY_MAX + 2];
    struct syn_line l, m;
    const char *back = NULL;
    FILE *fp;
    int known = 1;

    if (store_now(said, AIS_TS_MAX) != 0 || syn_open(a, &fp) != 0)
        return -1;
    snprintf(said + strlen(said), sizeof said - AIS_TS_MAX, "|%s|%s", x, y);
    while (fp != NULL && back == NULL && line_next(fp, &l)) {
        const char *o = strcmp(l.x, x) == 0 ? y : strcmp(l.x, y) == 0 ? x : NULL;
        long at = ftell(fp);
        if (o == NULL || !line_in(fp, &l))
            continue;
        rewind(fp);
        while (back == NULL && line_next(fp, &m))
            if (m.kind == '-' && strcmp(m.x, o) == 0 && strcmp(m.id, l.id) == 0)
                back = o;
        fseek(fp, at, SEEK_SET);
    }
    while (known && back == NULL) {              /* the same two in one second: another id */
        content_hash(said, id);
        memcpy(said, id, SYN_ID);
        known = 0;
        if (fp != NULL)
            rewind(fp);
        while (fp != NULL && !known && line_next(fp, &m))
            known = strcmp(m.id, id) == 0 || strcmp(m.with, id) == 0;
    }
    if (fp != NULL && syn_close(fp, 0) != 0)
        return -1;
    if (back != NULL)
        return say_in(a, back, l.id);
    return (say_in(a, x, id) != 0 || say_in(a, y, id) != 0) ? -1 : 0;
}

int syn_join(ais *a, const char *key, const char *other, int max)
{
    syn_group g, h;
    struct syn_ids in, on;
    int rc = -1;

    if (key == NULL || other == NULL || !key_is_one(key) || !key_is_one(other))
        return -3;
    if (store_wlock(a) != 0)
        return -1;
    if (syn_of(a, key, &g) == 0 && syn_of(a, other, &h) == 0) {
        const char *x = syn_key(&g, 0), *y = syn_key(&h, 0);
        if (g.n == 0 || h.n == 0 || strcmp(x, y) == 0)
            rc = -3;
        else if (syn_has(&g, y))
            rc = 0;
        else if (g.n + h.n > max)
            rc = -2;
        else if (syn_ids_of(a, x, &in) == 0 && syn_ids_of(a, y, &on) == 0)
            rc = (in.n > 0 && on.n > 0) ? say_one(a, in.id[0], on.id[0])
               : (in.n > 0)             ? say_in(a, y, in.id[0])
               : (on.n > 0)             ? say_in(a, x, on.id[0])
                                        : say_pair(a, x, y);
    }
    store_wunlock(a);
    return rc;
}

int ais_synonym_add(ais *a, const char *key, const char *other)
{
    if (key == NULL || other == NULL || due_key_check(key) == 1 || due_key_check(other) == 1)
        return -3;
    return syn_join(a, key, other, AIS_SYN_MAX);
}

int ais_synonym_del(ais *a, const char *key)
{
    syn_group g;
    struct syn_ids in;
    int i, rc = -1;

    if (key == NULL || store_wlock(a) != 0)
        return -1;
    if (syn_of(a, key, &g) == 0 && syn_ids_of(a, g.n > 0 ? syn_key(&g, 0) : "", &in) == 0) {
        rc = (g.n < 2) ? 1 : 0;
        for (i = 1; i < in.n && rc == 0; i++)        /* the others stay together */
            rc = say_one(a, in.id[0], in.id[i]);
        if (rc == 0)
            while ((rc = say_out(a, syn_key(&g, 0))) > 0)
                ;
    }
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
    struct syn_line l, m;
    struct syn_ids ids, done;                    /* DONE saves time, the file decides */
    syn_group g;
    char out[sizeof g.pool];
    FILE *fp;
    int i, rc = 0;

    if (syn_open(a, &fp) != 0)
        return -1;
    if (fp == NULL)
        return 0;
    done.n = 0;
    while (rc == 0 && line_next(fp, &l)) {
        long at = ftell(fp);
        size_t n = 0;
        if (ids_has(&done, l.id) || !line_in(fp, &l))
            continue;
        g.n = g.used = ids.n = 0;
        group_add(&g, l.x);
        group_walk(fp, &g, &ids, "");
        for (i = 0; i < ids.n; i++)
            ids_add(&done, ids.id[i]);
        rewind(fp);                              /* a group is listed at its first tag */
        while (line_next(fp, &m) && !(syn_has(&g, m.x) && line_in(fp, &m)))
            ;
        if (ftell(fp) == at && g.n > 1) {
            group_sort(&g);
            for (i = 0; i < g.n; i++)
                n += (size_t)snprintf(out + n, sizeof out - n, "%s%s", i ? " " : "", syn_key(&g, i));
            rc = cb(out, ctx);
        }
        fseek(fp, at, SEEK_SET);
    }
    return syn_close(fp, rc);
}
