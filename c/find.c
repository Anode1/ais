/* find.c -- content search. See find.h. Same shape as ais_dump: stream the
 * store one record at a time, drop tombstoned ids, emit only lines whose value
 * contains the needle, compared case-insensitively (key_fold_cp). An empty needle
 * matches every value. Memory is bounded by the line buffer in store.c. */
#include <stdio.h>
#include <string.h>

#include "common.h"
#include "key.h"       /* key_fold_cp */
#include "store.h"     /* store_each_record */
#include "compact.h"   /* tomb_contains    */
#include "find.h"

/* The next character of S, folded. A byte that is no UTF-8 is none of them, though
 * its number is one's. */
static unsigned long find_next(const char **s)
{
    unsigned char b = (unsigned char)**s;
    unsigned long c;
    int len;

    if (b < 0x80) {
        (*s)++;
        return (b >= 'A' && b <= 'Z') ? b + 32ul : b;
    }
    c = key_utf8_cp(*s, &len);
    *s += len;
    return (len == 1) ? 0x200000ul + b : key_fold_cp(c);
}

/* Case-insensitive substring. Not strcasestr() or tolower(): what they fold above
 * 0x7F is a locale question, and a match must answer it the same on every machine
 * (the key-encoding rule). An empty NEEDLE matches, as strstr's does. */
static const char *find_ci(const char *hay, const char *needle)
{
    for (;; hay++) {
        const char *h = hay, *n = needle;

        do
            if (*n == '\0')
                return hay;
        while (*h != '\0' && find_next(&h) == find_next(&n));
        if (*hay == '\0')
            return NULL;
    }
}

struct find_ctx {
    ais        *a;
    const char *needle;
    FILE       *out;
    long        matched;   /* live lines printed: the CLI exits 1 on zero */
};

static int find_line(long id, const char *ts, const char *keys,
                     const char *value, void *vp)
{
    struct find_ctx *F = vp;
    int t;

    (void)ts;
    (void)keys;
    if (find_ci(value, F->needle) == NULL)
        return 0;                  /* this value does not match: skip */
    t = tomb_contains(F->a, id);
    if (t < 0)
        return -1;
    if (t == 0) {
        fprintf(F->out, "%ld|%s\n", id, value);
        F->matched++;
    }
    return 0;
}

long ais_find(ais *a, const char *needle, FILE *out)
{
    struct find_ctx F;
    F.a = a;
    F.needle = needle;
    F.out = out;
    F.matched = 0;
    if (store_each_record(a, find_line, &F) < 0)
        return -1;
    return F.matched;
}
