/* stats.c -- index statistics. See stats.h.
 *
 * Streaming throughout: store and tomb are read line by line into one fixed
 * buffer, the idx/ tree is walked with opendir/readdir. Peak footprint is the
 * struct/buffer sizes, never the data (STYLE.md: bounded memory). */
#define _DEFAULT_SOURCE      /* dirent */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>

#include "common.h"
#include "compact.h"   /* tomb_contains: the tomb is not id-ordered */
#include "stats.h"
#include "store.h"     /* store_gets, store_side_gets */

/* Parse the leading id of a store/tomb line ("id|..." or "id\n").
 * Returns the id (> 0), or 0 if the line has no parseable id. */
static long stats_line_id(const char *line)
{
    char *end;
    long id;

    errno = 0;
    id = strtol(line, &end, 10);
    if (end == line || id <= 0)
        return 0;   /* blank / non-numeric line: ignore it */
    return id;
}

/* Count distinct ids in "<dir>/<name>", a file of "id|...." lines, deduping
 * against the previous id only -- bounded memory. The count is exact only when
 * each id's entries are adjacent; the tomb is in delete order, not id order, so
 * that holds only while each id has one entry. A missing file counts as 0.
 * Returns 0 on success, -1 on error. */
static int stats_count_ids(const ais *a, const char *name, long *out)
{
    char path[AIS_PATH_MAX];
    char line[AIS_LINE_MAX];
    FILE *fp;
    long count = 0, prev = 0;
    int n, rc = 0;

    *out = 0;
    n = snprintf(path, sizeof(path), "%s/%s", a->dir, name);
    if (n < 0 || (size_t)n >= sizeof(path))
        return -1;

    fp = fopen(path, "r");
    if (fp == NULL)
        return (errno == ENOENT) ? 0 : -1;   /* absent -> 0 */

    while (store_side_gets(line, sizeof(line), fp) != NULL) {
        long id = stats_line_id(line);
        if (id == 0 || id == prev)
            continue;   /* skip blanks and continuation lines of the same id */
        count++;
        prev = id;
    }
    if (ferror(fp))
        rc = -1;
    if (fclose(fp) != 0)
        rc = -1;
    if (rc == 0)
        *out = count;
    return rc;
}

/* Count distinct LIVE record ids: store ids not present in tomb. The store IS
 * id-ordered (ids are monotonic and it is append-only), but the TOMB IS NOT --
 * it is in delete order. A streaming merge over both would miscount as soon as a
 * higher id is deleted before a lower one (delete 3 then 1: the head advances
 * past 1 and never comes back), so the tomb is asked per id. Memory stays O(1);
 * the tomb is small and tomb_contains early-exits on a hit. Returns 0, or -1. */
int ais_count_live(const ais *a, long *out)
{
    char spath[AIS_PATH_MAX];
    char line[AIS_LINE_MAX];
    FILE *sf = NULL;
    long count = 0, maxseen = 0;
    int sn, rc = 0;

    *out = 0;
    sn = snprintf(spath, sizeof(spath), "%s/store", a->dir);
    if (sn < 0 || (size_t)sn >= sizeof(spath))
        return -1;

    sf = fopen(spath, "r");
    if (sf == NULL)
        return (errno == ENOENT) ? 0 : -1;   /* no store -> 0 live records */

    while (store_gets(line, sizeof(line), sf, NULL) != NULL) {
        long id = stats_line_id(line);
        int  t;
        /* Count an id the FIRST time it appears, by taking only ids ABOVE the
         * highest counted so far. Comparing with the PREVIOUS line's id is not
         * enough: --add appends a continuation line carrying an OLD id at the END
         * of the store, so the two lines of a multi-link record are not adjacent.
         * First occurrences ascend -- ids are monotonic, the store is append-only,
         * and compaction rewrites in store order -- so each is counted exactly
         * once and every continuation, whose id can only be lower or equal, is
         * skipped. */
        if (id == 0 || id <= maxseen)
            continue;   /* blank, or another link line of an id already counted */
        maxseen = id;

        t = tomb_contains(a, id);
        if (t < 0) { rc = -1; break; }
        if (t == 1)
            continue;   /* tombstoned: not live */
        count++;
    }
    if (ferror(sf))
        rc = -1;

    if (fclose(sf) != 0)
        rc = -1;

    if (rc == 0)
        *out = count;
    return rc;
}

/* Count key files under idx/<p>/ by walking each prefix dir. Non-dir or
 * unreadable prefix entries are skipped (corruption stays local). A missing
 * idx/ counts as 0. Returns 0 on success, -1 on error. */
static int stats_count_keys(const ais *a, long *out)
{
    char idxdir[AIS_PATH_MAX];
    DIR *idx = NULL;
    struct dirent *pe;
    long count = 0;
    int rc = 0;

    *out = 0;
    if (snprintf(idxdir, sizeof(idxdir), "%s/idx", a->dir) >= (int)sizeof(idxdir))
        return -1;

    idx = opendir(idxdir);
    if (idx == NULL)
        return (errno == ENOENT) ? 0 : -1;   /* no idx/ -> 0 keys */

    while ((pe = readdir(idx)) != NULL) {
        char pdir[AIS_PATH_MAX];
        DIR *pd;
        struct dirent *ke;

        if (pe->d_name[0] == '.')   /* skip "." and ".." */
            continue;
        if (snprintf(pdir, sizeof(pdir), "%s/%s", idxdir, pe->d_name)
                >= (int)sizeof(pdir))
            continue;
        pd = opendir(pdir);
        if (pd == NULL)
            continue;   /* not a dir (or unreadable): stay local, skip */
        while ((ke = readdir(pd)) != NULL) {
            if (ke->d_name[0] == '.')
                continue;
            count++;
        }
        closedir(pd);
    }
    closedir(idx);

    *out = count;
    return rc;
}

int ais_stats(ais *a, FILE *out)
{
    long records = 0, keys = 0, deleted = 0;

    if (ais_count_live(a, &records) != 0)
        return -1;
    if (stats_count_keys(a, &keys) != 0)
        return -1;
    if (stats_count_ids(a, "tomb", &deleted) != 0)
        return -1;

    fprintf(out, "records: %ld\n", records);
    fprintf(out, "keys: %ld\n", keys);
    fprintf(out, "deleted: %ld\n", deleted);
    return 0;
}
