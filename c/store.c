/* store.c -- append-only store, monotonic id, writer lock. See store.h. */
#define _DEFAULT_SOURCE      /* flock, mkdir, fdopen via BSD/POSIX */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <limits.h>        /* LONG_MAX: can an offset reach 11 digits here? */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/file.h>
#endif
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "common.h"
#include "store.h"
#include "win.h"          /* flock + mkdir shims on native Windows; empty on POSIX */

/* Build "<dir>/<name>" into OUT. Returns 0, or -1 if it would not fit. */
static int store_path(const ais *a, const char *name, char *out, size_t outsz)
{
    int n = snprintf(out, outsz, "%s/%s", a->dir, name);
    if (n < 0 || (size_t)n >= outsz)
        return -1;
    return 0;
}

/* True if P[i..i+n) are all ASCII digits. */
static int ts_digits(const char *p, int i, int n)
{
    for (; n > 0; n--, i++)
        if (p[i] < '0' || p[i] > '9')
            return 0;
    return 1;
}

/* One second later, on the canonical "YYYY-MM-DDThh:mm:ssZ" form. Civil
 * arithmetic, not timegm()/mktime() (non-standard and local-time respectively);
 * the string is already UTC. Returns 0, or -1 if TS is not that exact form. */
static int atoi_n(const char *p, int off, int n)
{
    int v = 0;
    while (n-- > 0)
        v = v * 10 + (p[off++] - '0');
    return v;
}

int store_ts_next_second(const char *ts, char *out, size_t outsz)
{
    static const int mdays[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    int y, mo, d, h, mi, se, last;

    if (ts == NULL || strlen(ts) != 20 || !store_looks_like_ts(ts))
        return -1;
    y  = atoi_n(ts, 0, 4);  mo = atoi_n(ts, 5, 2);  d  = atoi_n(ts, 8, 2);
    h  = atoi_n(ts, 11, 2); mi = atoi_n(ts, 14, 2); se = atoi_n(ts, 17, 2);
    if (mo < 1 || mo > 12 || d < 1)
        return -1;

    if (++se > 59) { se = 0; if (++mi > 59) { mi = 0; if (++h > 23) { h = 0;
        last = mdays[mo - 1];
        if (mo == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0))
            last = 29;
        if (++d > last) { d = 1; if (++mo > 12) { mo = 1; y++; } }
    } } }
    return (snprintf(out, outsz, "%04d-%02d-%02dT%02d:%02d:%02dZ",
                     y, mo, d, h, mi, se) == 20) ? 0 : -1;
}

/* Does field-2 of a store line hold a timestamp? Tells a v2 line
 * (id|ts|keys|value) from a legacy v1 line (id|keys|value). Accepts the engine's
 * own "YYYY-MM-DDThh:mm:ssZ" (v3) and "YYYY-MM-DDThh:mm:ss" (v2), and the
 * hand-written "YYYY-MM-DD" and "YYYY-MM-DDThh:mm", always anchored and ending
 * at '|'/EOL. The lower bound is a FULL date: a bare year or "YYYY-MM" stays a
 * KEY, tagging by year ("photos 2026") being common. A malformed date fails
 * here and the line reads as a dateless v1 record -- only the date is dropped,
 * never the id, keys or value. */
int store_looks_like_ts(const char *p)
{
    int i;

    for (i = 0; i < 10; i++)              /* need at least a full date present */
        if (p[i] == '\0')
            return 0;
    if (p[4] != '-' || p[7] != '-' ||
        !ts_digits(p, 0, 4) || !ts_digits(p, 5, 2) || !ts_digits(p, 8, 2))
        return 0;
    if (p[10] == '|' || p[10] == '\0')
        return 1;                         /* date only:  YYYY-MM-DD */
    if (p[10] != 'T')
        return 0;
    if (p[11] == '\0' || p[12] == '\0' || p[13] != ':' ||
        p[14] == '\0' || p[15] == '\0' ||
        !ts_digits(p, 11, 2) || !ts_digits(p, 14, 2))
        return 0;
    if (p[16] == '|' || p[16] == '\0')
        return 1;                         /* to the minute:  ...Thh:mm */
    if (p[16] != ':' || p[17] == '\0' || p[18] == '\0' || !ts_digits(p, 17, 2))
        return 0;
    if (p[19] == '|' || p[19] == '\0')
        return 1;                         /* to the second:  ...Thh:mm:ss (v2) */
    if (p[19] == 'Z')                     /* UTC:  ...Thh:mm:ssZ (v3) */
        return p[20] == '|' || p[20] == '\0';
    return 0;
}

/* Split a store line in place: "id|ts|keys|value" (v2) or "id|keys|value" (v1,
 * *ts comes back ""). Trims the trailing newline. On success sets *id, *ts,
 * *keys, *value (pointers into LINE) and returns 0. -1 if malformed. */
static int store_parse(char *line, long *id, char **ts, char **keys, char **value)
{
    char *p, *bar, *end;
    size_t len = strlen(line);

    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
        line[--len] = '\0';

    bar = strchr(line, '|');
    if (bar == NULL)
        return -1;
    *bar = '\0';
    *id = strtol(line, &end, 10);
    end += strspn(end, " \t");            /* a hand edit may leave "1 |" */
    if (*id <= 0 || *end != '\0')         /* "12026-12-24T...|": id 1 that lost its bar */
        return -1;

    p = bar + 1;                          /* field 2: ts (v2) or keys (v1) */
    if (store_looks_like_ts(p)) {
        *ts = p;
        bar = strchr(p, '|');
        if (bar == NULL) {                /* ts but no keys/value (degenerate) */
            *keys = p + strlen(p);
            *value = *keys;
            return 0;
        }
        *bar = '\0';
        p = bar + 1;
    } else {
        *ts = line + strlen(line);        /* "" -- a legacy v1 line */
    }

    *keys = p;
    bar = strchr(p, '|');
    if (bar == NULL)
        *value = p + strlen(p);           /* empty value */
    else {
        *bar = '\0';
        *value = bar + 1;
    }
    return 0;
}

int store_now(char *buf, size_t bufsz)
{
    time_t now = time(NULL);
    struct tm *gt = gmtime(&now);          /* UTC: one canonical instant across devices */

    buf[0] = '\0';
    if (gt == NULL || strftime(buf, bufsz, "%Y-%m-%dT%H:%M:%SZ", gt) == 0) {
        buf[0] = '\0';
        return -1;
    }
    return 0;
}

/* Stable content hash of a record's VALUE -- its cross-device identity, since put
 * dedups by value (keys are labels that union on merge). FNV-1a 64-bit as 16 hex
 * chars + NUL. NOT a security hash. Same value -> same hash on any device. */
void content_hash(const char *value, char out[17])
{
    unsigned long long h = 1469598103934665603ULL;   /* FNV-1a offset basis */
    const char *p;
    for (p = value; *p != '\0'; p++) { h ^= (unsigned char)*p; h *= 1099511628211ULL; }
    snprintf(out, 17, "%016llx", h);
}


/* The on-disk format version (INDEX/version). 0 if the file is absent (a legacy
 * index predating versioning). Returns the version, or -1 on error. */
static long store_read_version(const ais *a)
{
    char path[AIS_PATH_MAX];
    char buf[32];
    FILE *fp;
    long v = 0;

    if (store_path(a, "version", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "r");
    if (fp == NULL)
        return (errno == ENOENT) ? 0 : -1;
    if (fgets(buf, sizeof(buf), fp) != NULL)
        v = atol(buf);
    fclose(fp);
    return v;
}

int store_write_version(const ais *a)
{
    char path[AIS_PATH_MAX];
    FILE *fp;

    if (store_path(a, "version", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "w");
    if (fp == NULL)
        return -1;
    fprintf(fp, "%d\n", AIS_FORMAT_VERSION);
    if (store_side_close(fp) != 0)
        return -1;
    return 0;
}

/* The id on the LAST line of the store, or 0 when the store is absent or empty;
 * *AT is where that line starts, or -1 past the tail read here.
 * Reads the tail only, so it costs a seek rather than a scan. Ids are assigned
 * monotonically and lines are appended, so this is a lower bound on the highest
 * id present -- enough to catch a next_id cache that would reissue a live one. */
static long store_last_line_id(const ais *a, long *at)
{
    char path[AIS_PATH_MAX], buf[4096];
    FILE *fp;
    long size, want, id = 0;
    size_t n, i, start = 0;

    if (at != NULL)
        *at = -1;
    if (store_path(a, "store", path, sizeof(path)) != 0)
        return 0;
    fp = fopen(path, "rb");
    if (fp == NULL)
        return 0;
    if (fseek(fp, 0, SEEK_END) != 0 || (size = ftell(fp)) <= 0) { fclose(fp); return 0; }
    want = (size < (long)sizeof buf) ? size : (long)sizeof buf - 1;
    if (fseek(fp, size - want, SEEK_SET) != 0) { fclose(fp); return 0; }
    n = fread(buf, 1, (size_t)want, fp);
    fclose(fp);
    if (n == 0)
        return 0;
    buf[n] = '\0';
    if (buf[n - 1] == '\n')                  /* ignore the terminator of the last line */
        n--;
    for (i = n; i > 0; i--) {                /* back up to the start of that line */
        if (buf[i - 1] == '\n') { start = i; break; }
    }
    id = atol(buf + start);
    if (at != NULL && (start > 0 || want == size))
        *at = size - want + (long)start;
    return (id > 0) ? id : 0;
}

/* How many ids "off" has a slot for, 0 without one. */
static long off_slots(const ais *a)
{
    char path[AIS_PATH_MAX];
    struct stat st;

    if (store_path(a, "off", path, sizeof(path)) != 0 || stat(path, &st) != 0)
        return 0;
    return (long)(st.st_size / AIS_OFF_WIDTH);
}

long store_peek_next_id(const ais *a)
{
    char nidpath[AIS_PATH_MAX];
    FILE *fp;
    long cached = 0;

    if (store_path(a, "next_id", nidpath, sizeof(nidpath)) != 0)
        return -1;
    fp = fopen(nidpath, "r");
    if (fp != NULL) {
        char buf[64], *end;
        if (fgets(buf, sizeof(buf), fp) != NULL) {
            cached = strtol(buf, &end, 10);
            if (*end != '\n')               /* cut short: "10" for "1000" */
                cached = 0;
        }
        fclose(fp);
    }
    /* A cache that is positive can still be WRONG, and wrong in the one direction
     * that costs data: below an id the store already holds. A write interrupted
     * part-way leaves a truncated but parseable number ("10" for "1000"), and a
     * whole-folder file sync can pair a winning `store` with another device's
     * `next_id`. The next put then reissues a LIVE id, so one value silently
     * names two records, recall returns the wrong one, and a single tombstone
     * takes both. The last line's id is a cheap lower bound on the highest id in
     * the store (a merge can append a value line for an older id, so it is a
     * bound and not the maximum), and so is the number of slots in "off": a
     * cache at or below either is provably unusable. */
    if (cached > 0 && cached > store_last_line_id(a, NULL) && cached > off_slots(a))
        return cached;                      /* good cache: the O(1) fast path */
    /* Cache absent, unparseable, or below an id the store holds (see above). Trusting it would reset ids to
     * 1 and reissue live ones, colliding records silently. */
    return store_recover_next_id(a);
}

int store_load_next_id(ais *a)
{
    long nid = store_peek_next_id(a);

    if (nid < 0)
        return -1;
    a->next_id = nid;
    return 0;
}

int store_open(ais *a, const char *dir)
{
    char lockpath[AIS_PATH_MAX];
    int n;

    a->lock_fd = -1;
    a->purge_deletes = 0;
    a->next_id = 1;
    a->survivals = 0;
    a->discard = NULL;               /* a front end opts in with ais_on_discard */
    a->discard_ctx = NULL;
    a->seq_off = -1;                 /* no line resolved yet (store_value_seq) */
    a->seq_id = 0;
    a->put_created = 0;
    a->compact_kept = 0;
    a->compact_dropped = 0;

    n = snprintf(a->dir, sizeof(a->dir), "%s", dir);
    if (n < 0 || (size_t)n >= sizeof(a->dir))
        return -1;

    if (mkdir(a->dir, 0777) != 0 && errno != EEXIST)
        return -1;

    /* Open the lock file but DO NOT lock here: reads take no lock, writers take
     * the exclusive lock per mutating op (store_wlock). A long-lived reader such
     * as `ais serve` never blocks the CLI or an agent. */
    if (store_path(a, "lock", lockpath, sizeof(lockpath)) != 0)
        return -1;
    a->lock_fd = open(lockpath, O_CREAT | O_RDWR, 0666);
    if (a->lock_fd < 0)
        return -1;

    if (store_load_next_id(a) != 0)
        goto fail;

    /* format version: stamp a new or legacy index; refuse a future format
     * rather than risk misreading an index a newer ais wrote. */
    {
        long v = store_read_version(a);
        if (v < 0)
            goto fail;
        if (v > AIS_FORMAT_VERSION) {
            /* Reached by a user whose devices share one index folder and who has
             * upgraded only some of them: the index is intact, this ais is the
             * old part, and saying so stops a "fix" by deleting files. */
            fprintf(stderr,
                    "ais: this index was written by a newer ais (format v%ld; "
                    "this one speaks v%d).\n"
                    "     Your data is fine and nothing has been changed. Update ais "
                    "on this device\n"
                    "     to open it -- opening it with this version could undo edits "
                    "made on the others.\n", v, AIS_FORMAT_VERSION);
            goto fail;
        }
        /* Stamp a new (v0) index and upgrade an older one in place: once this ais
         * writes a v2 line into it, a v1 ais must not open it (it would misread
         * the ts as keys). v2 reads v1 lines, so the upgrade is safe and one-way. */
        if (v < AIS_FORMAT_VERSION && store_write_version(a) != 0)
            goto fail;
    }
    return 0;

fail:
    close(a->lock_fd);
    a->lock_fd = -1;
    return -1;
}

/* Take the exclusive writer lock for one mutating op (blocking: a second writer
 * waits rather than failing). A caller that will assign ids reloads next_id
 * after this. Returns 0/-1. */
int store_wlock(ais *a)
{
    if (a->lock_fd < 0)
        return -1;
    return flock(a->lock_fd, LOCK_EX) == 0 ? 0 : -1;
}

void store_wunlock(ais *a)
{
    if (a->lock_fd >= 0)
        flock(a->lock_fd, LOCK_UN);
}

void store_close(ais *a)
{
    /* No lock is held between ops and each write persists next_id under the lock;
     * re-saving a possibly-stale in-memory next_id here would clobber a concurrent
     * writer, so close only releases the fd. */
    if (a->lock_fd >= 0) {
        close(a->lock_fd);
        a->lock_fd = -1;
    }
}

int store_save_next_id(const ais *a)
{
    char path[AIS_PATH_MAX];
    FILE *fp;

    if (store_path(a, "next_id", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "w");
    if (fp == NULL)
        return -1;
    fprintf(fp, "%ld\n", a->next_id);
    if (store_side_close(fp) != 0)
        return -1;
    return 0;
}

int store_line_fits(long id, const char *ts, const char *keys, const char *value, int say)
{
    int need;

    /* A record is ONE line: an embedded newline ends the fgets on read and drops
     * everything after it (silent, unrecoverable loss). Keys are already
     * '|'/control-sanitized upstream; a multi-line value is refused here. */
    if (strpbrk(value, "\r\n") != NULL || strpbrk(keys, "\r\n") != NULL) {
        if (say)
            fprintf(stderr, "ais: value spans multiple lines -- use --doc for multi-line/large values\n");
        return 0;
    }

    /* The whole record must round-trip through one AIS_LINE_MAX fgets on read; refuse one
     * that would not (large content belongs in a --doc blob, not inline). */
    need = (ts != NULL && ts[0] != '\0')
         ? snprintf(NULL, 0, "%ld|%s|%s|%s\n", id, ts, keys, value)
         : snprintf(NULL, 0, "%ld|%s|%s\n", id, keys, value);
    if (need < 0 || need >= AIS_LINE_MAX) {
        if (say)
            fprintf(stderr, "ais: record too long (%d bytes; max %d) -- use --doc for large values\n",
                    need, AIS_LINE_MAX - 1);
        return 0;
    }
    /* And it must fit the WIRE, which is not the same bound. An extra value on a
     * multi-value record travels as "M|<ts>|<hash>|<value>", 41 bytes of frame
     * against the store line's id and keys: a value with short keys can fit the
     * store and not the frame, and the importer then refuses the whole line and
     * the record reaches the peer missing that value. Saving it is the last point
     * at which the user can be told, so tell them here. */
    if ((size_t)strlen(value) + AIS_WIRE_FRAME_MAX >= AIS_LINE_MAX) {
        if (say)
            fprintf(stderr, "ais: value too long to sync (%d bytes; max %d) -- use --doc\n",
                    (int)strlen(value), (int)(AIS_LINE_MAX - AIS_WIRE_FRAME_MAX - 1));
        return 0;
    }
    return 1;
}

int store_append(const ais *a, long id, const char *ts,
                 const char *keys, const char *value, long *start)
{
    char path[AIS_PATH_MAX];
    FILE *fp;

    if (!store_line_fits(id, ts, keys, value, 1))
        return -1;
    if (store_path(a, "store", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "a+");
    if (fp == NULL)
        return -1;

    /* NEVER append onto an unterminated last line. A record can be 64 KB
     * (AIS_LINE_MAX) against stdio's 4 KB buffer, so one append is several
     * write() calls and a power cut or ENOSPC between them leaves a partial line.
     * Appending onto it fuses the two records into one line: store_parse takes
     * the whole following record as the value, and the next compaction rewrites
     * the fused line verbatim. Two records lost, silently.
     *
     * The newline is added rather than the tail truncated: a store is meant to be
     * hand-editable and an editor leaving no final newline is ordinary, so that
     * last line can be a COMPLETE record. A genuinely torn one is then damaged
     * alone (STYLE.md: "corruption must stay local and recoverable"). No fsync:
     * a disk flush per save to narrow a window this already makes survivable;
     * compact.c's rename commit takes the same view. */
    if (fseek(fp, 0, SEEK_END) == 0) {
        long sz = ftell(fp);
        if (sz > 0 && fseek(fp, sz - 1, SEEK_SET) == 0) {
            int last = fgetc(fp);
            if (fseek(fp, 0, SEEK_END) == 0 && last != EOF && last != '\n')
                fputc('\n', fp);
        }
        if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return -1; }
    }

    /* AFTER the tail is closed: the size beforehand is off by one whenever the
     * healing newline was written, and an "off" entry built from it points at
     * that newline instead of the record. -1 (seek/tell failure) becomes the
     * absent sentinel downstream, which only costs the reader a fallback scan. */
    if (start != NULL)
        *start = (fseek(fp, 0, SEEK_END) == 0) ? ftell(fp) : -1;

    if (ts != NULL && ts[0] != '\0')
        fprintf(fp, "%ld|%s|%s|%s\n", id, ts, keys, value);   /* v2 */
    else
        fprintf(fp, "%ld|%s|%s\n", id, keys, value);          /* legacy */
    if (store_side_close(fp) != 0)
        return -1;
    return 0;
}

char *store_gets(char *buf, size_t sz, FILE *fp, int *zeros)
{
    size_t len = 0;                  /* bytes kept so far */

    if (zeros != NULL)
        *zeros = 0;

    for (;;) {
        char  *p = buf + len;
        size_t room = sz - len, n, r;
        int    done = 0;

        if (fgets(p, (int)room, fp) == NULL)
            return (len > 0) ? buf : NULL;
        n = strlen(p);
        if ((n > 0 && p[n - 1] == '\n') || n == room - 1)
            return buf;              /* a line, or a full buffer: no more zeros */
        if (feof(fp)) {              /* an unterminated tail, up to its zeros */
            if (zeros != NULL && len + n == 0)
                *zeros = 1;
            return (len + n > 0) ? buf : NULL;
        }
        if (zeros != NULL && *zeros == 0)
            *zeros = (int)(len + n) + 1;
        /* fgets stopped at a newline or filled P: either way no byte before the
         * first newline is left over from an earlier line */
        for (r = n; r < room - 1 && !done; r++)
            if (p[r] != '\0') {
                done = (p[r] == '\n');
                p[n++] = p[r];
            }
        p[n] = '\0';
        len += n;
        if (done || sz - len < 2)
            return buf;
    }
}

char *store_side_gets(char *buf, size_t sz, FILE *fp)
{
    size_t n;
    int c;

    /* strlen stops at a zero byte, so only a whole line ends at its newline */
    while (buf[sz - 1] = 'x', fgets(buf, (int)sz, fp) != NULL) {
        n = strlen(buf);
        if (n > 0 && buf[n - 1] == '\n')
            return buf;
        if (buf[sz - 1] == '\0' && buf[sz - 2] != '\n')     /* BUF filled mid-line */
            while ((c = fgetc(fp)) != EOF && c != '\n')
                ;
    }
    return NULL;
}

FILE *store_side_append(const char *path)
{
    FILE *fp = fopen(path, "a+");
    long end;
    int last;

    if (fp == NULL)
        return NULL;
    if (fseek(fp, -1L, SEEK_END) == 0 &&     /* fails on an empty file */
        (last = fgetc(fp)) != EOF && last != '\n') {
        for (end = ftell(fp) - 1; end > 0; end--)
            if (fseek(fp, end - 1, SEEK_SET) != 0 || fgetc(fp) == '\n')
                break;
        if (end < 0 || fflush(fp) != 0 || ftruncate(fileno(fp), end) != 0) {
            fclose(fp);
            return NULL;
        }
    }
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    return fp;
}

int store_side_close(FILE *fp)
{
    int bad = ferror(fp);

    return (fclose(fp) != 0 || bad) ? -1 : 0;
}

int store_read_line(char *buf, size_t sz, FILE *fp)
{
    int c, zeros;

    if (store_gets(buf, sz, fp, &zeros) == NULL)
        return 0;
    if (zeros > 0 && buf[0] != '\n' && strcspn(buf, "|") >= (size_t)(zeros - 1))
        buf[0] = '|';                /* zeros in the id: what is left names another record */
    if (strchr(buf, '\n') != NULL)
        return 1;
    if (feof(fp))                    /* a final line with no trailing newline */
        return 1;
    while ((c = fgetc(fp)) != EOF && c != '\n')   /* drop the oversized remainder */
        ;
    return -1;
}

/* One over-long store line, named by where it starts. The store is hand-editable
 * and whole-folder sync copies it verbatim, so a line past AIS_LINE_MAX is a
 * thing that arrives. Read with fgets it came back as TWO records: a tail that
 * parsed became a live record the file never held (and --compact then wrote it
 * into the store), and a tail that did not parse silently truncated the value.
 * It is one corrupt line, skipped whole. */
static void store_warn_long(long off)
{
    fprintf(stderr, "ais: warning: the store line at byte %ld is longer than %d bytes; "
                    "skipped as one corrupt line\n", off, AIS_LINE_MAX - 1);
}

/* a line a power cut or a hand edit damaged; the next compaction drops it */
static void store_warn_damaged(long off)
{
    fprintf(stderr, "ais: warning: the store line at byte %ld is damaged; skipped\n", off);
}

int store_find_value(const ais *a, const char *value, long *out_id)
{
    char path[AIS_PATH_MAX];
    char line[AIS_LINE_MAX];
    FILE *fp;
    int rc = 0;

    if (store_path(a, "store", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "r");
    if (fp == NULL)
        return (errno == ENOENT) ? 0 : -1;   /* no store yet -> not found */

    for (;;) {
        long id, here = ftell(fp);
        char *ts, *keys, *val;
        int  r = store_read_line(line, sizeof(line), fp);
        if (r == 0)
            break;
        if (r < 0) { store_warn_long(here); continue; }
        if (store_parse(line, &id, &ts, &keys, &val) != 0)
            continue;
        if (strcmp(val, value) == 0) {
            *out_id = id;
            rc = 1;
            break;
        }
    }
    fclose(fp);
    return rc;
}

int store_each_record_off(const ais *a, store_off_cb cb, void *ctx)
{
    char path[AIS_PATH_MAX];
    char line[AIS_LINE_MAX];
    FILE *fp;
    int rc = 0;

    if (store_path(a, "store", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "r");
    if (fp == NULL)
        return (errno == ENOENT) ? 0 : -1;

    for (;;) {
        long id, here = ftell(fp);
        char *ts, *keys, *val;
        int  r = store_read_line(line, sizeof(line), fp);
        if (r == 0)
            break;
        if (r < 0) { store_warn_long(here); continue; }
        if (store_parse(line, &id, &ts, &keys, &val) != 0) {
            size_t k = strspn(line, " \t\r\n");
            /* not blank, or blank for the zeros dropped from it (+2: "\r\n") */
            if (line[k] != '\0' || ftell(fp) - here > (long)k + 2)
                store_warn_damaged(here);
            continue;
        }
        rc = cb(id, here, ts, keys, val, ctx);
        if (rc != 0)
            break;
    }
    fclose(fp);
    return rc;
}

/* store_each_record in store_off_cb shape: one scan loop, two signatures. */
struct each_rec { store_rec_cb cb; void *ctx; };

static int each_rec_cb(long id, long off, const char *ts, const char *keys,
                       const char *value, void *vp)
{
    struct each_rec *e = vp;
    (void)off;
    return e->cb(id, ts, keys, value, e->ctx);
}

int store_each_record(const ais *a, store_rec_cb cb, void *ctx)
{
    struct each_rec e;

    e.cb = cb;
    e.ctx = ctx;
    return store_each_record_off(a, each_rec_cb, &e);
}

/* The highest leading id in the side file NAME, or MAX if that is higher. An id
 * far above everything before it is two run together ("1234" cut short and
 * "1235|..." after it, as earlier releases appended): taken, it would size "off"
 * and "mts" by itself, and on a 32-bit long overflow. */
#define ID_JUMP_MAX 100000L
static long side_max_id(const ais *a, const char *name, long max)
{
    char path[AIS_PATH_MAX], line[AIS_KEY_MAX + 128];
    FILE *fp;

    if (store_path(a, name, path, sizeof(path)) != 0 || (fp = fopen(path, "r")) == NULL)
        return max;
    while (store_side_gets(line, sizeof line, fp) != NULL) {
        long id = strtol(line, NULL, 10);
        if (id > max && id - max <= ID_JUMP_MAX)
            max = id;
    }
    fclose(fp);
    return max;
}

long store_recover_next_id(const ais *a)
{
    char path[AIS_PATH_MAX];
    char line[AIS_LINE_MAX];
    FILE *fp;
    long maxid = 0, seen;

    if (store_path(a, "store", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "r");
    if (fp == NULL && errno != ENOENT)
        return -1;
    while (fp != NULL) {
        long id, here = ftell(fp);
        char *ts, *keys, *val;
        int  r = store_read_line(line, sizeof(line), fp);
        if (r == 0)
            break;
        if (r < 0) { store_warn_long(here); continue; }
        if (store_parse(line, &id, &ts, &keys, &val) != 0)
            continue;
        if (id > maxid)
            maxid = id;
    }
    if (fp != NULL)
        fclose(fp);
    /* A deleted record leaves the store at compaction, and its tomb line stays:
     * its id given out again is a record born deleted. "off" has one slot per id
     * ever issued, so its length is the count. */
    if (off_slots(a) > maxid)
        maxid = off_slots(a);
    do {                                 /* its lines are in the order of deletion */
        seen = maxid;
        maxid = side_max_id(a, "tomb", maxid);
        maxid = side_max_id(a, "ktomb", maxid);
    } while (maxid != seen);
    return maxid + 1;
}

/* --- record fast path: "off" (id->offset) and "multi" (multi-line ids) ----- */

void off_write(FILE *fp, long offset)
{
    long v = (offset < 0) ? 0L : offset + 1;   /* +1: 0 = absent */
#if LONG_MAX > 2147483647L
    if (v >= 100000000000L)                    /* 11 digits (~90 GB); 12 would break the
                                                * fixed AIS_OFF_WIDTH stride and misalign
                                                * every later entry. Emit the absent
                                                * sentinel: off_get then falls back to a
                                                * scan instead of returning wrong offsets.
                                                * A 32-bit long (Windows) cannot reach 11
                                                * digits, so there the check is left out
                                                * rather than compiled as always false. */
        v = 0;
#endif
    fprintf(fp, "%011ld\n", v);
}

int off_append(const ais *a, long offset)
{
    char path[AIS_PATH_MAX];
    FILE *fp;

    if (store_path(a, "off", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "a");
    if (fp == NULL)
        return -1;
    off_write(fp, offset);
    if (store_side_close(fp) != 0)
        return -1;
    return 0;
}

int off_consistent(const ais *a, long next_id)
{
    char path[AIS_PATH_MAX];
    struct stat st;
    long want = (next_id - 1) * (long)AIS_OFF_WIDTH;

    if (store_path(a, "off", path, sizeof(path)) != 0)
        return 0;
    if (stat(path, &st) != 0)
        return (errno == ENOENT && want == 0) ? 1 : 0;   /* fresh index: ok */
    return (st.st_size == want) ? 1 : 0;
}

int off_shift(const ais *a, long from, long delta)
{
    char path[AIS_PATH_MAX];
    char buf[AIS_OFF_WIDTH + 1];
    FILE *fp;
    long slot = 0;

    if (delta == 0)
        return 0;
    if (store_path(a, "off", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "r+");
    if (fp == NULL)
        return (errno == ENOENT) ? 0 : -1;
    for (;; slot++) {
        long v;
        if (fseek(fp, slot * (long)AIS_OFF_WIDTH, SEEK_SET) != 0) break;
        if (fread(buf, 1, AIS_OFF_WIDTH, fp) != (size_t)AIS_OFF_WIDTH) break;
        buf[AIS_OFF_WIDTH] = '\0';
        v = atol(buf);
        if (v == 0 || v - 1 <= from)
            continue;                        /* absent, or before the edit */
        if (fseek(fp, slot * (long)AIS_OFF_WIDTH, SEEK_SET) != 0) { fclose(fp); return -1; }
        off_write(fp, v - 1 + delta);
    }
    if (ferror(fp)) { fclose(fp); return -1; }
    return (fclose(fp) == 0) ? 0 : -1;
}

int off_get(const ais *a, long id, long *offset)
{
    char path[AIS_PATH_MAX];
    char buf[AIS_OFF_WIDTH + 1];
    FILE *fp;
    long v;

    if (id <= 0)
        return 0;
    if (store_path(a, "off", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "r");
    if (fp == NULL)
        return (errno == ENOENT) ? 0 : -1;   /* no off -> caller scans */
    if (fseek(fp, (long)(id - 1) * AIS_OFF_WIDTH, SEEK_SET) != 0) {
        fclose(fp);
        return 0;
    }
    if (fread(buf, 1, AIS_OFF_WIDTH, fp) != (size_t)AIS_OFF_WIDTH) {
        fclose(fp);
        return 0;                            /* short: id beyond the index */
    }
    fclose(fp);
    buf[AIS_OFF_WIDTH] = '\0';
    v = atol(buf);
    if (v == 0)
        return 0;                            /* sentinel: absent (a gap) */
    *offset = v - 1;
    return 1;
}

int store_value_at(const ais *a, long id, long offset, ais_val_cb cb, void *ctx)
{
    char path[AIS_PATH_MAX];
    char line[AIS_LINE_MAX];
    FILE *fp;
    long lid;
    char *ts, *keys, *val;

    if (store_path(a, "store", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "r");
    if (fp == NULL)
        return -1;
    if (fseek(fp, offset, SEEK_SET) != 0) {
        fclose(fp);
        return 0;
    }
    if (store_read_line(line, sizeof(line), fp) != 1) {   /* over-long: not a record */
        fclose(fp);
        return 0;
    }
    fclose(fp);
    if (store_parse(line, &lid, &ts, &keys, &val) != 0)
        return 0;
    if (lid != id)
        return 0;                            /* offset stale: caller scans */
    (void)ts;
    (void)keys;
    cb(id, val, ctx);
    return 1;
}

int store_value_seq(ais *a, long id, ais_val_cb cb, void *ctx)
{
    char path[AIS_PATH_MAX];
    char line[AIS_LINE_MAX];
    FILE *fp;
    int rc = 0;

    if (store_path(a, "store", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "r");
    if (fp == NULL)
        return (errno == ENOENT) ? 0 : -1;

    /* Resume only when the cursor is behind the wanted id AND the remembered
     * offset still holds the line it held last time; a store rewritten or
     * compacted underneath fails the id check and the scan restarts from the
     * top. Wrong is impossible, stale merely costs the restart. */
    if (a->seq_off < 0 || a->seq_id >= id ||
        fseek(fp, a->seq_off, SEEK_SET) != 0)
        rewind(fp);
    else {
        long lid;
        char *ts, *keys, *val;
        if (store_read_line(line, sizeof(line), fp) != 1 ||
            store_parse(line, &lid, &ts, &keys, &val) != 0 || lid != a->seq_id)
            rewind(fp);
    }

    for (;;) {
        long pos, lid;
        char *ts, *keys, *val;
        int r;
        pos = ftell(fp);
        if (pos < 0)
            break;
        r = store_read_line(line, sizeof(line), fp);
        if (r == 0)
            break;                       /* EOF: miss -> caller falls back */
        if (r < 0) { store_warn_long(pos); continue; }   /* one corrupt line */
        if (store_parse(line, &lid, &ts, &keys, &val) != 0)
            continue;
        if (lid == id) {
            a->seq_off = pos;            /* the cursor: re-validated next call */
            a->seq_id = id;
            cb(id, val, ctx);
            rc = 1;
            break;
        }
        if (lid > id)
            break;                       /* passed it: miss -> caller falls back */
    }
    fclose(fp);
    return rc;
}

/* Like store_value_at, but parses the WHOLE record (id|ts|keys|value) at OFFSET
 * and forwards it to a store_rec_cb, so the timeline reads each row of its page
 * without another scan. 1 served, 0 stale/mismatch, -1 error. */
int store_record_at(const ais *a, long id, long offset, store_rec_cb cb, void *ctx)
{
    char path[AIS_PATH_MAX];
    char line[AIS_LINE_MAX];
    FILE *fp;
    long lid;
    char *ts, *keys, *val;

    if (store_path(a, "store", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "r");
    if (fp == NULL)
        return -1;
    if (fseek(fp, offset, SEEK_SET) != 0) {
        fclose(fp);
        return 0;
    }
    if (store_read_line(line, sizeof(line), fp) != 1) {   /* over-long: not a record */
        fclose(fp);
        return 0;
    }
    fclose(fp);
    if (store_parse(line, &lid, &ts, &keys, &val) != 0)
        return 0;
    if (lid != id)
        return 0;                            /* offset stale */
    cb(id, ts, keys, val, ctx);
    return 1;
}

int multi_append(const ais *a, long id)
{
    char path[AIS_PATH_MAX];
    FILE *fp;

    if (store_path(a, "multi", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "a+");
    if (fp == NULL)
        return -1;
    /* not store_side_append: a torn end cut off would leave the file looking
     * sound with an id missing. It is closed as a damaged line for multi_heal. */
    if (fseek(fp, -1L, SEEK_END) == 0 && fgetc(fp) != '\n') {
        fseek(fp, 0, SEEK_END);
        fwrite("\0\n", 1, 2, fp);
    }
    fseek(fp, 0, SEEK_END);
    fprintf(fp, "%ld\n", id);
    if (store_side_close(fp) != 0)
        return -1;
    return 0;
}

int multi_contains(const ais *a, long id)
{
    char path[AIS_PATH_MAX];
    char line[64];
    FILE *fp;
    int found = 0, zeros;

    if (store_path(a, "multi", path, sizeof(path)) != 0)
        return -1;
    fp = fopen(path, "r");
    if (fp == NULL)
        return (errno == ENOENT) ? 0 : -1;   /* no multi -> none are multi */
    /* a damaged line may have named ID: a needless yes only costs a full scan,
     * until multi_heal at the next open */
    while (store_gets(line, sizeof(line), fp, &zeros) != NULL) {
        if (atol(line) == id || zeros || strchr(line, '\n') == NULL) {
            found = 1;
            break;
        }
    }
    fclose(fp);
    return found || zeros;                   /* zeros: at the file's end */
}

int store_id_cmp(const void *pa, const void *pb)
{
    long a = *(const long *)pa, b = *(const long *)pb;
    return (a < b) ? -1 : (a > b);
}

void multi_ids_load(const ais *a, struct multi_ids *m)
{
    char path[AIS_PATH_MAX], line[64];
    struct stat st;
    FILE *fp;
    int zeros = 0, i, n = 0, cap;

    m->n = 0; m->id = NULL; m->seen = NULL;
    if (store_path(a, "multi", path, sizeof(path)) != 0 || (fp = fopen(path, "r")) == NULL)
        return;
    /* a line is a digit and a newline at the least */
    if (fstat(fileno(fp), &st) != 0 || st.st_size / 2 >= INT_MAX / 16) {
        fclose(fp);
        return;
    }
    cap = (int)(st.st_size / 2) + 1;
    m->id = malloc((size_t)cap * (sizeof(long) + 1));
    if (m->id == NULL) {
        fclose(fp);
        return;
    }
    m->seen = (unsigned char *)(m->id + cap);
    while (store_gets(line, sizeof(line), fp, &zeros) != NULL) {
        if (zeros || strchr(line, '\n') == NULL || n == cap) {
            zeros = 1;
            break;
        }
        m->id[n++] = atol(line);
    }
    fclose(fp);
    if (zeros)
        return;                              /* damaged: n stays 0 */
    qsort(m->id, (size_t)n, sizeof(long), store_id_cmp);
    for (i = 0; i < n; i++) {                /* each id once */
        if (m->n == 0 || m->id[m->n - 1] != m->id[i])
            m->id[m->n++] = m->id[i];
    }
    memset(m->seen, 0, (size_t)m->n);
}

struct derive { long max, n, cap; long *id; };

static int derive_line(long id, const char *ts, const char *keys, const char *value, void *vp)
{
    struct derive *d = vp;

    (void)ts; (void)keys; (void)value;
    if (id > d->max) {
        d->max = id;
    } else {
        if (d->n < d->cap)
            d->id[d->n] = id;
        d->n++;
    }
    return 0;
}

int multi_ids_derive(const ais *a, struct multi_ids *m)
{
    struct derive d = { 0, 0, 0, NULL };
    long i, n;

    free(m->id);
    m->n = 0; m->id = NULL; m->seen = NULL;
    if (store_each_record(a, derive_line, &d) < 0)
        return -1;
    if (d.n == 0)
        return 0;
    if (d.n >= INT_MAX / 16 || (d.id = malloc((size_t)d.n * (sizeof(long) + 1))) == NULL)
        return -1;
    d.cap = d.n; d.n = 0; d.max = 0;
    if (store_each_record(a, derive_line, &d) < 0) {
        free(d.id);
        return -1;
    }
    n = (d.n < d.cap) ? d.n : d.cap;         /* a writer may have added lines since */
    qsort(d.id, (size_t)n, sizeof(long), store_id_cmp);
    m->id = d.id;
    m->seen = (unsigned char *)(d.id + d.cap);
    for (i = 0; i < n; i++) {
        if (m->n == 0 || m->id[m->n - 1] != m->id[i])
            m->id[m->n++] = m->id[i];
    }
    memset(m->seen, 0, (size_t)m->n);
    return 0;
}

struct heal { FILE *out; long max; };

/* First lines come in ascending id order, so one at or below the highest seen is
 * a record's further line. */
static int heal_line(long id, const char *ts, const char *keys, const char *value, void *vp)
{
    struct heal *h = vp;
    (void)ts; (void)keys; (void)value;
    if (id > h->max)
        h->max = id;
    else if (fprintf(h->out, "%ld\n", id) < 0)
        return -1;
    return 0;
}

int multi_heal(ais *a)
{
    char path[AIS_PATH_MAX], newp[AIS_PATH_MAX], line[64];
    struct heal h;
    struct stat st;
    long last, at, first;
    int damaged = 0, zeros = 0, rc = -1;
    FILE *fp;

    if (store_path(a, "multi", path, sizeof(path)) != 0 ||
        store_path(a, "multi.new", newp, sizeof(newp)) != 0)
        return -1;
    fp = fopen(path, "r");
    if (fp != NULL) {
        while (!damaged && store_gets(line, sizeof(line), fp, &zeros) != NULL)
            damaged = zeros || strchr(line, '\n') == NULL;
        /* emptied: a compaction of an earlier release leaves it so too */
        damaged = damaged || zeros || (fstat(fileno(fp), &st) == 0 && st.st_size == 0);
        fclose(fp);
    } else if (errno != ENOENT)
        return -1;
    /* its last line lost whole: the store ends in a further value it lacks */
    if (!damaged && (last = store_last_line_id(a, &at)) > 0 &&
        off_get(a, last, &first) == 1 && first < at)
        damaged = (multi_contains(a, last) == 0);
    if (!damaged)
        return 0;
    if (store_wlock(a) != 0)
        return -1;
    h.max = 0;
    h.out = fopen(newp, "w");
    if (h.out != NULL) {
        rc = store_each_record(a, heal_line, &h);
        at = ftell(h.out);
        if (store_side_close(h.out) != 0 || at < 0)
            rc = -1;
        if (rc == 0 && at == 0) {            /* no such record: no file */
            remove(newp);
            rc = (remove(path) == 0 || errno == ENOENT) ? 0 : -1;
        } else if (rc != 0 || rename(newp, path) != 0) {
            remove(newp);
            rc = -1;
        }
    }
    store_wunlock(a);
    return rc;
}
