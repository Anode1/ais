/* damage.c -- what a power cut or a full disk leaves costs the damaged line only.
 *
 * A small index is saved once. Then, for every byte offset of every file in it
 * and each of four kinds of damage (one zero byte, two, zeros to the end, cut
 * there), the damaged index saves a note, deletes one, edits one and compacts
 * twice. Every note whose line was not touched must keep its text and tags, a
 * deleted one must stay deleted, the three new changes must hold, and the
 * timeline must list exactly the notes that are there. The same for synonyms.
 *
 * Usage: damage DIR KIND     (a directory it may fill; the kind of damage, 0..3) */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "ais.h"
#include "compact.h"

#define NOTES 14                /* ids 1..14, so "12" cut short is another note */
#define IDS   20                /* room for the note saved after the damage     */
#define DELNOW 9
#define EDITNOW 10

struct file { char name[64]; char *data; long n; };
struct view { char text[IDS + 1][160], tags[IDS + 1][160], recent[IDS + 1], syn[200]; };

static struct file files[96];
static int nfiles;
static char dir[256];
static long cases, failures;
static const char *hows[] = { "zero byte", "two zero bytes", "zeros to the end", "cut" };

static int add_text(long id, const char *v, void *out)
{ (void)id; strcat(out, "<"); strncat(out, v, 40); strcat(out, ">"); return 0; }
static int add_tag(long id, const char *k, void *out)
{ (void)id; strcat(out, " "); strcat(out, k); return 0; }

static int add_recent(long id, const char *ts, const char *keys, const char *v, void *out)
{ (void)ts; (void)keys; (void)v; if (id >= 1 && id <= IDS) ((char *)out)[id] = 1; return 0; }

static int add_syn(const char *group, void *out)
{ strcat(out, "<"); strncat(out, group, 20); strcat(out, ">"); return 0; }

static void look(ais *a, struct view *w)
{
    long i;
    memset(w, 0, sizeof *w);
    for (i = 1; i <= IDS; i++) {
        if (tomb_contains(a, i) == 0)
            ais_record(a, i, add_text, w->text[i]);
        if (w->text[i][0])
            ais_keys_of_ids(a, &i, 1, add_tag, w->tags[i]);
    }
    ais_timeline(a, 0, 2 * IDS, NULL, NULL, add_recent, w->recent);
    ais_synonyms(a, add_syn, w->syn);
}

/* Read every file under DIR/REL into files[] (KEEP), or remove them all. */
static void walk(const char *rel, int keep)
{
    char path[600], sub[320];
    DIR *d;
    struct dirent *e;
    struct stat st;

    snprintf(path, sizeof path, "%s/%s", dir, rel);
    if ((d = opendir(path)) == NULL)
        return;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        snprintf(sub, sizeof sub, "%s%s%s", rel, *rel ? "/" : "", e->d_name);
        snprintf(path, sizeof path, "%s/%s", dir, sub);
        if (stat(path, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            walk(sub, keep);
        } else if (!keep) {
            unlink(path);
        } else if (nfiles < 96) {
            struct file *f = &files[nfiles++];
            FILE *fp = fopen(path, "rb");
            snprintf(f->name, sizeof f->name, "%.63s", sub);
            f->data = calloc((size_t)st.st_size + 1, 1);
            f->n = fp ? (long)fread(f->data, 1, (size_t)st.st_size, fp) : 0;
            if (fp) fclose(fp);
        }
    }
    closedir(d);
}

static void put_file(const char *name, const char *data, long n)
{
    char path[512], *s;
    FILE *fp;
    snprintf(path, sizeof path, "%s/%s", dir, name);
    for (s = path + strlen(dir) + 1; (s = strchr(s, '/')) != NULL; s++) {
        *s = '\0'; mkdir(path, 0777); *s = '/';
    }
    if ((fp = fopen(path, "wb")) == NULL)
        return;
    fwrite(data, 1, (size_t)n, fp);
    fclose(fp);
}

static void fail(const struct file *f, const char *how, long at, const char *when,
                 long id, const char *what)
{
    if (failures++ < 40)
        printf("  FAIL %s %s at byte %ld, %s: note %ld %s\n", f->name, how, at, when, id, what);
}

/* The notes whose line [from,to) of F touches; a lost newline touches the next. */
static void touched(const struct file *f, long from, long to, char *hit)
{
    long s = 0, e;
    memset(hit, 0, IDS + 1);
    for (; s < f->n; s = e + 1) {
        long id = atol(f->data + s);
        for (e = s; e < f->n && f->data[e] != '\n'; e++)
            ;
        if (id >= 1 && id <= IDS && s < to && e >= from)
            hit[id] = 1;
        if (e >= from && e < to && e + 1 < f->n) {
            id = atol(f->data + e + 1);
            if (id >= 1 && id <= IDS)
                hit[id] = 1;
        }
    }
}

static void one_case(struct file *f, int kind, long at, const struct view *was)
{
    static const char *whens[] = { "at once", "after compaction", "after a second" };
    const char *how = hows[kind];
    long end = kind == 0 ? at + 1 : kind == 1 ? at + 2 : f->n, i, now = 0;
    int r, byid = !strcmp(f->name, "store") || !strcmp(f->name, "tomb") || !strcmp(f->name, "ktomb");
    int index = !strncmp(f->name, "idx/", 4);
    /* an id gone from "multi" with its whole line shows only at a compaction (LAYOUT.md) */
    int whole = !strcmp(f->name, "multi") && kind == 3 && at > 0 && f->data[at - 1] == '\n';
    int syn = !strcmp(f->name, "synonyms");         /* aa=bb, then yy=zz, two lines each */
    long pair2 = syn ? strchr(strchr(f->data, '\n') + 1, '\n') - f->data + 1 : 0;
    char hit[IDS + 1] = {0}, *d;
    struct view w;
    ais a;

    if (end > f->n)
        return;
    cases++;
    if (byid)
        touched(f, at, end, hit);
    walk("", 0);
    for (i = 0; i < nfiles; i++)
        if (&files[i] != f)
            put_file(files[i].name, files[i].data, files[i].n);
    d = malloc((size_t)f->n + 1);
    memcpy(d, f->data, (size_t)f->n);
    memset(d + at, 0, (size_t)(end - at));
    put_file(f->name, d, kind == 3 ? at : f->n);
    free(d);

    for (r = 0; r < 3; r++) {
        if (ais_open(&a, dir) != 0) { fail(f, how, at, whens[r], 0, "the index does not open"); return; }
        if (r == 0) {
            now = ais_put(&a, "new", "saved after");
            if (now <= NOTES - 2 || now > IDS)      /* 13, 14: known to the store alone */
                fail(f, how, at, whens[r], now, "is the id of the new note");
            if (ais_del(&a, DELNOW) != 0)
                fail(f, how, at, whens[r], DELNOW, "cannot be deleted");
            if (!hit[EDITNOW] && ais_set_value(&a, EDITNOW, "text 10", "edited 10") != 0)
                fail(f, how, at, whens[r], EDITNOW, "cannot be edited");
            if (ais_synonym_add(&a, "mm", "nn") != 0)
                fail(f, how, at, whens[r], 0, "a synonym is refused");
        } else if (ais_compact(&a) != 0) {
            fail(f, how, at, whens[r], 0, "compaction fails");
        }
        look(&a, &w);
        ais_close(&a);
        if (now > 0 && now <= IDS &&
            (strcmp(w.text[now], "<saved after>") != 0 || strstr(w.tags[now], " new") == NULL))
            fail(f, how, at, whens[r], now, "was just saved and is not there");
        if (strstr(w.syn, "<mm nn>") == NULL || (at >= pair2 && strstr(w.syn, "<aa bb>") == NULL) ||
            ((!syn || end < pair2) && strstr(w.syn, "<yy zz>") == NULL))
            fail(f, how, at, whens[r], 0, "a synonym is lost");
        if (w.text[DELNOW][0])
            fail(f, how, at, whens[r], DELNOW, "was just deleted and is there");
        if (!hit[EDITNOW] && strcmp(w.text[EDITNOW], "<edited 10>") != 0)
            fail(f, how, at, whens[r], EDITNOW, "lost its edit");
        for (i = 1; i <= IDS; i++)
            if (!!w.text[i][0] != w.recent[i])
                fail(f, how, at, whens[r], i, w.recent[i] ? "is listed and gone" : "is not listed");
        for (i = 1; i <= NOTES; i++) {
            if (i == DELNOW || i == EDITNOW || i == now)
                continue;
            if (hit[i] && strcmp(f->name, "store") == 0)
                continue;                           /* its own line is the damaged one */
            if (was->text[i][0] && !w.text[i][0])
                fail(f, how, at, whens[r], i, "is lost");
            else if (hit[i])
                continue;                           /* its deletion or removed tag may be undone */
            else if (!was->text[i][0] && w.text[i][0])
                fail(f, how, at, whens[r], i, "was deleted and is back");
            else if (strcmp(was->text[i], w.text[i]) != 0 && !(whole && r == 0))
                fail(f, how, at, whens[r], i, "has another text");
            else if (strcmp(was->tags[i], w.tags[i]) != 0 && !(index && r == 0))
                fail(f, how, at, whens[r], i, "has other tags");
        }
    }
}

int main(int argc, char **argv)
{
    struct view was;
    char keys[32], text[32];
    int i, kind;
    long at;
    ais a;

    if (argc != 3)
        return 2;
    kind = atoi(argv[2]);
    snprintf(dir, sizeof dir, "%s", argv[1]);
    if (freopen("/dev/null", "w", stderr) == NULL || ais_open(&a, dir) != 0)
        return 2;
    for (i = 1; i <= NOTES; i++) {
        snprintf(keys, sizeof keys, "t%d all", i);
        snprintf(text, sizeof text, "text %02d", i);
        ais_put(&a, keys, text);
    }
    ais_add(&a, 2, "second of 2");
    ais_add(&a, 13, "second of 13");
    ais_set_value(&a, 3, "text 03", "edited 03");
    ais_update(&a, 7, "-t7");
    ais_update(&a, 8, "extra");
    ais_del(&a, 5);
    ais_put(&a, "t5 all", "text 05");               /* deleted, then saved again */
    ais_del(&a, 11);
    ais_del(&a, 12);
    ais_synonym_add(&a, "aa", "bb");
    ais_synonym_add(&a, "yy", "zz");
    look(&a, &was);
    ais_close(&a);
    walk("", 1);
    for (i = 0; i < nfiles; i++)
        for (at = 0; at < files[i].n; at++)
            one_case(&files[i], kind, at, &was);
    printf("  %s %s: %ld damaged indexes, %ld failures\n", failures ? "FAIL" : "ok  ",
           hows[kind], cases, failures);
    return failures != 0;
}
