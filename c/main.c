/* main.c -- the AIS command-line front end (getopt_long).
 *
 * Grammar (flag-based, so every tag stays reachable):
 *   bare args     KEYS -- the default action is recall (-o = OR, else AND)
 *   -v VALUE      store VALUE under the keys (repeat -v = one multi-link
 *                 record; -v - reads values from stdin, one per line)
 *   -k KEY        an explicit key (the same as a bare KEY)
 *   -i            interactive: ask keys per piped line
 *   --CMD         a command: find add update set del del-under (del-key, its
 *                 old name) untag synonym del-synonym dedupe-docs dump keys
 *                 tags timeline due stats compact init import
 *                 import-interactively import-bookmarks import-keep export
 *                 sync sync-folder where serve mcp project default switch
 *                 indexes forget doc. Operands are the bare args; values come
 *                 through -v. The list is longopts[] below; keep them in step.
 * No bare word is ever a command, so a tag named "doc" or "find" recalls fine.
 *
 * INDEX location precedence: -f DIR > nearest .ais/ > the current named index
 * (or the saved default) in ~/.ais/config > the built-in ~/.ais (see locate.h).
 * No env vars -- the index comes from argv. The CLI front-end (this file, feed.c
 * and import.c) calls die(); the
 * engine modules return codes.
 */
#define _DEFAULT_SOURCE          /* getopt_long */
#define _POSIX_C_SOURCE 200809L  /* strtok_r */
#include <getopt.h>
#include <stdio.h>
#include <unistd.h>    /* access: -f requires an existing index; isatty: tty hint */
#include <stdlib.h>
#include <errno.h>
#include <string.h>

#include "ais.h"
#include "win.h"          /* realpath shim on native Windows; empty on POSIX */
#include "compact.h"   /* tomb_contains: do not offer to delete a deleted record */
#include "doc.h"           /* ais_doc_is_blob: recall cats a document, not its path */
#include "help.h"
#include "log.h"
#include "feed.h"
#include "stats.h"
#include "find.h"
#include "import.h"
#include "locate.h"
#include "mcp.h"
#include "serve.h"
#include "sync.h"
#include "secret.h"
#include "key.h"          /* key_encode: --synonym prints one tag's group */
#include "due.h"          /* due_key_check: warn once about a key that never comes due */

/* Stamped from the git tag at build time (-DAIS_VERSION, c/Makefile, the single
 * source of truth). This default applies only to a build with no git tag. */
#ifndef AIS_VERSION
#define AIS_VERSION "0.0.0-dev"
#endif

#ifndef UNIT_TEST

/* ---- get / record output ------------------------------------------------ */

/* For each surviving id, print its record's values (one line per link),
 * "id|value". A keyed record with no link yet prints "id|". */
struct get_ctx {
    ais *a;
    long matched;       /* ids seen: zero matches exits 1, like grep         */
    int  printed_any;   /* per-id: did ais_record emit at least one value?   */
    int  reveal;        /* interactive recall at a tty: reveal "aisc:" secrets */
    int  reveal_failed; /* a secret was asked for and not given (wrong pass) */
};

static int print_value(long id, const char *value, void *vp)
{
    struct get_ctx *g = vp;
    char path[AIS_PATH_MAX];
    FILE *f;
    if (g->reveal && secret_is_marked(value)) {
        /* decrypt-dialog to /dev/tty, not stdout. A wrong passphrase (or a blob
         * that will not open) is nothing done, and `ais --help` says nothing
         * done exits non-zero: the recall printed no secret, so a script that
         * checked the status would otherwise have read success. */
        if (secret_reveal(id, value, g->a->dir) != 0)
            g->reveal_failed = 1;
    } else if (ais_doc_is_blob(g->a, value, path, sizeof path)
               && (f = ais_blob_fopen(path, 0)) != NULL) {
        char buf[8192];                         /* a document blob: cat its CONTENT, not the path */
        size_t r;
        int last = '\n';
        printf("%ld|", id);
        while ((r = fread(buf, 1, sizeof buf, f)) > 0) {
            fwrite(buf, 1, r, stdout);
            last = (unsigned char)buf[r - 1];
        }
        fclose(f);
        if (last != '\n')
            putchar('\n');                      /* keep records line-separated */
    } else {
        printf("%ld|%s\n", id, value);     /* opaque: a normal value, or an "aisc:" blob */
    }
    g->printed_any = 1;
    return 0;
}

static int on_id(long id, void *vp)
{
    struct get_ctx *g = vp;
    g->matched++;
    g->printed_any = 0;
    ais_record(g->a, id, print_value, g);
    if (!g->printed_any)
        printf("%ld|\n", id);   /* keyed but value-less */
    return 0;
}

/* Before a record is tombstoned, discard any file the INDEX made for it -- an
 * encrypted blob (shredded) or a document blob (removed) -- so its content does
 * not outlive the record. A value that points at one of the user's own files is
 * untouched. VP is the index dir. */
static int shred_value_cb(long id, const char *value, void *vp)
{
    (void)id;
    ais_doc_discard((const char *)vp, value);
    return 0;
}

/* The group ENC is in, "" any: printed, or with QUIET only found. GROUP has a space
 * between its tags. */
struct syn_want { char enc[AIS_KEY_MAX]; int quiet, found; };
static int syn_print(const char *group, void *vp)
{
    struct syn_want *w = vp;
    const char *p = group;
    size_t n = strlen(w->enc);

    if (n > 0) {
        while (p != NULL && !(strncmp(p, w->enc, n) == 0 && (p[n] == ' ' || p[n] == '\0')))
            if ((p = strchr(p, ' ')) != NULL)
                p++;
        if (p == NULL)
            return 0;
    }
    w->found = 1;
    if (!w->quiet)
        puts(group);
    return 0;
}

/* --synonym KEY OTHER...: each OTHER becomes a synonym of KEY. KEY: its group. None: all
 * of them. The names are the NK of K (-k), then the NV bare ones of V. */
static int cmd_synonym(ais *a, const char *const *k, int nk, char *const *v, int nv)
{
    const char *key = nk ? k[0] : nv ? v[0] : NULL;
    struct syn_want w = { "", 0, 0 };
    char enc[AIS_KEY_MAX];
    int i, r;

    if (key != NULL && key_encode(key, w.enc, sizeof w.enc) != 0)
        die("--synonym: '%s' is no tag", key);
    for (i = 0; i < nk + nv && nk + nv > 1; i++) {      /* all good before the first is added */
        const char *s = (i < nk) ? k[i] : v[i - nk];
        if (!key_is_one(s) || key_encode(s, enc, sizeof enc) != 0)
            die("--synonym: '%s' is not one tag (no blank, comma or '|', no leading '-')", s);
        if (due_key_check(s) == 1)
            die("--synonym: '%s' is a due date", s);
        if (i > 0 && strcmp(enc, w.enc) == 0)
            die("--synonym: '%s' and '%s' are the same tag", key, s);
    }
    for (i = 1; i < nk + nv; i++) {
        const char *s = (i < nk) ? k[i] : v[i - nk];
        if ((r = ais_synonym_add(a, key, s)) == -2)
            die("--synonym: stopped at '%s': with '%s' that is too many synonyms", s, key);
        if (r != 0)
            die("--synonym: cannot write the synonyms");
    }
    if (ais_synonyms(a, syn_print, &w) < 0)
        die("cannot read the synonyms");
    if (key != NULL && !w.found) {
        fprintf(stderr, "'%s' has no synonym\n", key);
        return 1;
    }
    return 0;
}

/* del-key preview: count the records a key would take with it. VP is a long *. */
static int delkey_count_cb(long id, void *vp)
{
    (void)id;
    (*(long *)vp)++;
    return 0;
}

/* One preview line per record, on STDERR. Not the recall printer, which writes
 * to stdout (`ais --del-key k > file` would put the kill-list in the file, not
 * above the prompt), prints every link and cats a --doc blob whole (burying the
 * record boundaries), and reveals secrets (prompting for passphrases in the
 * middle of a delete confirmation). FIRST value only, truncated, never decrypted. */
#define DELKEY_PREVIEW_MAX 10
#define DELKEY_VALUE_WIDTH 68
struct delkey_preview { ais *a; long shown; };

/* Prints the record's FIRST value only -- a --doc blob or a ten-link record must
 * not bury the record boundaries -- and counts the rest, so the manifest cannot
 * understate what the delete takes. VP is a long * (links seen). */
static int delkey_line_cb(long id, const char *value, void *vp)
{
    long *nlink = vp;

    if ((*nlink)++ == 0)
        fprintf(stderr, "  %ld|%.*s%s\n", id, DELKEY_VALUE_WIDTH, value,
                strlen(value) > (size_t)DELKEY_VALUE_WIDTH ? "..." : "");
    return 0;
}

/* Print one manifest entry, and count them: one walk of the posting, so the
 * manifest and the count cannot disagree. */
static int delkey_show_cb(long id, void *vp)
{
    struct delkey_preview *p = vp;

    if (p->shown < DELKEY_PREVIEW_MAX) {
        long nlink = 0;
        ais_record(p->a, id, delkey_line_cb, &nlink);
        if (nlink > 1)
            fprintf(stderr, "     (+%ld more link%s on this record)\n",
                    nlink - 1, nlink == 2 ? "" : "s");
    }
    p->shown++;
    return 0;
}

/* del-key pre-pass: for each matched id, shred its encrypted blobs. VP is the
 * ais handle (its ->dir is where blobs live). */
static int shred_id_cb(long id, void *vp)
{
    ais *a = vp;
    ais_record(a, id, shred_value_cb, a->dir);
    return 0;
}

/* Join the bare positionals argv[from..argc) and any -k keys into BUF as
 * space-separated keys. Returns 0/-1 (too long). */
static int collect_keys(char *const argv[], int from, int argc,
                        const char *const exk[], int nexk, char *buf, size_t bufsz)
{
    size_t used = 0;
    int i;

    buf[0] = '\0';
    for (i = from; i < argc; i++) {
        int n = snprintf(buf + used, bufsz - used, "%s%s", used ? " " : "", argv[i]);
        if (n < 0 || used + (size_t)n >= bufsz)
            return -1;
        used += (size_t)n;
    }
    for (i = 0; i < nexk; i++) {
        int n = snprintf(buf + used, bufsz - used, "%s%s", used ? " " : "", exk[i]);
        if (n < 0 || used + (size_t)n >= bufsz)
            return -1;
        used += (size_t)n;
    }
    return 0;
}

/* Refuse a key no posting file could be named after, before the write starts.
 * The engine refuses it too; this is what names WHICH key and how long, which
 * only the front end can say. */
static void check_keys_len(const char *keys)
{
    char bad[41];                     /* the first 40 bytes, enough to recognise */
    size_t len = 0;

    if (ais_keys_too_long(keys, bad, sizeof bad, &len))
        die("key too long: %lu bytes, the limit is %d: %s",
            (unsigned long)len, AIS_KEY_NAME_MAX, bad);
}

/* ---- default project key (prepended to the keys on every write) --------- */

/* Read the persistent default project (INDEX/project), trimmed, into OUT
 * (OUT is "" if the file is absent or empty). */
static void read_project(const ais *a, char *out, size_t outsz)
{
    char path[AIS_PATH_MAX];
    FILE *fp;
    size_t n;

    out[0] = '\0';
    if (snprintf(path, sizeof(path), "%s/project", a->dir) >= (int)sizeof(path))
        return;
    fp = fopen(path, "r");
    if (fp == NULL)
        return;
    if (fgets(out, (int)outsz, fp) != NULL) {
        n = strlen(out);
        while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' '))
            out[--n] = '\0';
    }
    fclose(fp);
}

/* Write the persistent default project; an empty KEY removes it. 0/-1. */
static int write_project(const ais *a, const char *key)
{
    char path[AIS_PATH_MAX];
    FILE *fp;

    if (snprintf(path, sizeof(path), "%s/project", a->dir) >= (int)sizeof(path))
        return -1;
    if (key == NULL || key[0] == '\0') {
        remove(path);                 /* clear the default */
        return 0;
    }
    fp = fopen(path, "w");
    if (fp == NULL)
        return -1;
    fprintf(fp, "%s\n", key);
    return (fclose(fp) == 0) ? 0 : -1;
}

/* The effective project key for this invocation, by precedence:
 *   -p flag (empty = explicit none) > the stored default (set via ais --project). */
static void resolve_project(const ais *a, const char *flag, int given,
                            char *out, size_t outsz)
{
    if (given) {                      /* -p given: its value wins ("" = none) */
        snprintf(out, outsz, "%s", flag ? flag : "");
        return;
    }
    read_project(a, out, outsz);      /* else the stored default */
}

/* OUT = "PROJECT KEYS" (two writes, so no "%s %s" truncation warning). */
static void build_keys(const char *project, const char *keys,
                       char *out, size_t outsz)
{
    size_t k = 0;

    out[0] = '\0';
    if (project[0] != '\0') {
        int n = snprintf(out, outsz, "%s", project);
        k = (n > 0) ? (size_t)n : 0;
    }
    if (keys[0] != '\0' && k < outsz)
        snprintf(out + k, outsz - k, "%s%s", k ? " " : "", keys);
}

/* Print one key per line to stdout (the ais_keys callback). */
static int print_key(const char *key, void *vp)
{
    FILE *out = vp;
    fputs(key, out);
    fputc('\n', out);
    return 0;
}

/* Print one tag as "<count>  <key>" (the ais_tags callback), busiest first. */
static int print_tag(const char *key, long count, void *vp)
{
    FILE *out = vp;
    fprintf(out, "%6ld  %s\n", count, key);
    return 0;
}

/* One timeline row, tab-separated for awk/grep: "WHEN\tKEYS\tVALUE". WHEN is
 * "YYYY-MM-DD HH:MM" (the engine writes seconds; we show to the minute) or the
 * literal "(undated)" so a dateless record is visible, not hidden. */
static int print_tl(long id, const char *ts, const char *keys,
                    const char *value, void *vp)
{
    FILE *out = vp;
    char when[24];
    char *t;

    (void)id;
    if (ts[0] == '\0')
        snprintf(when, sizeof(when), "(undated)");
    else {
        snprintf(when, sizeof(when), "%.16s", ts);   /* date + hh:mm */
        t = strchr(when, 'T');
        if (t != NULL)
            *t = ' ';
        if (strchr(ts, 'Z') != NULL)                 /* keep the UTC marker */
            strncat(when, "Z", sizeof(when) - strlen(when) - 1);
    }
    fprintf(out, "%s\t%s\t%s\n", when, keys[0] ? keys : "(no keys)", value);
    return 0;
}

/* The due rows (see ais_due): --due prints them as --timeline rows with the
 * record id in front, "ID\tWHEN\tKEYS\tVALUE", so Done is one command away
 * (ais --update ID -- -due:X); the hint before a recall or --timeline only
 * counts them. */
struct due_out { FILE *fp; long n; };
static int due_tl(long id, const char *ts, const char *keys, const char *value, void *vp)
{
    struct due_out *o = vp;
    o->n++;
    if (o->fp == NULL)
        return 0;
    fprintf(o->fp, "%ld\t", id);
    return print_tl(id, ts, keys, value, o->fp);
}

/* A key that starts "due:" but is not a date is stored as a plain key and
 * never comes due. Say so once per command, on stderr, for the first such key
 * in KEYS (space-separated; a "-key" is a detach and is skipped). */
static void warn_due_keys(const char *keys)
{
    const char *p = keys;

    while (*p != '\0') {
        size_t n;
        char tok[AIS_KEY_MAX];
        while (*p == ' ' || *p == '\t') p++;
        for (n = 0; p[n] != '\0' && p[n] != ' ' && p[n] != '\t'; n++)
            ;
        if (n == 0)
            break;
        if (n < sizeof tok && p[0] != '-') {
            memcpy(tok, p, n);
            tok[n] = '\0';
            if (due_key_check(tok) == 0) {
                fprintf(stderr, "ais: %s %s\n", tok, DUE_SHAPE_HINT);
                return;
            }
        }
        p += n;
    }
}

/* A value with nothing in it (empty, or blank space only) is refused at the
 * CLI as the MCP server refuses it: the index would hold a record no recall
 * can show. 1 = blank. */
static int value_blank(const char *v)
{
    for (; *v != '\0'; v++)
        if (*v != ' ' && *v != '\t' && *v != '\n' && *v != '\r')
            return 0;
    return 1;
}

/* The ID operand of --del, --update, --add and --set: a whole number from 1.
 * Returns it, or -1 having said why (a usage error, exit 2 at the caller). */
static long id_operand(const char *cmdname, const char *arg)
{
    char *end;
    long id;

    errno = 0;
    id = strtol(arg, &end, 10);
    if (end == arg || *end != '\0' || errno != 0 || id < 1) {
        fprintf(stderr, "ais: --%s needs a record ID, a number from 1, not '%s'\n",
                cmdname, arg);
        return -1;
    }
    return id;
}

/* Count a record's links without printing them (an ais_record callback). */
static int count_link_cb(long id, const char *value, void *vp)
{
    (void)id; (void)value;
    (*(long *)vp)++;
    return 0;
}

/* One line, "N due: ais --due", on stderr and only at a terminal, before a
 * recall or --timeline: a script reading stdout sees nothing new, and an index
 * with no due key costs one readdir. */
static void due_hint(ais *a)
{
    struct due_out o = { NULL, 0 };
    if (!isatty(STDERR_FILENO))
        return;
    if (ais_due(a, NULL, due_tl, &o) < 0 || o.n == 0)
        return;
    fprintf(stderr, "%ld due: ais --due\n", o.n);
}

/* One registered index as "<*| > name\tpath" for --indexes; '*' = the current. */
struct index_ctx { const char *cur; };
static int print_index(const char *name, const char *path, void *vp)
{
    struct index_ctx *ic = vp;
    printf("%c %s\t%s\n",
           (ic->cur[0] != '\0' && strcmp(name, ic->cur) == 0) ? '*' : ' ', name, path);
    return 0;
}

/* Returns how many records matched: the caller exits 1 on zero, like grep. */
/* Returns the number of records matched; *REVEAL_FAILED (when non-NULL) is set
 * if a secret was asked for at the terminal and not given. */
static long do_get(ais *a, char *const keys[], int nkeys, ais_mode mode,
                   int *reveal_failed)
{
    struct get_ctx g;
    g.a = a;
    g.matched = 0;
    g.printed_any = 0;
    g.reveal = secret_reveal_context();    /* only an interactive recall reveals secrets */
    g.reveal_failed = 0;
    if (ais_search(a, keys, nkeys, mode, 0, 0, on_id, &g) < 0)
        die("get failed");
    if (reveal_failed != NULL)
        *reveal_failed = g.reveal_failed;
    return g.matched;
}

/* --dedupe-docs: collect the copies to delete, and show each beside its keeper. */
struct dedupe_list { long *ids; long n, cap; int quiet; };

static int dedupe_show_cb(long keep_id, const char *keep_rel,
                          long copy_id, const char *copy_rel, void *vp)
{
    struct dedupe_list *L = vp;
    if (L->n == L->cap) {
        long cap = L->cap ? L->cap * 2 : 32;
        long *nv = realloc(L->ids, (size_t)cap * sizeof *nv);
        if (nv == NULL) return -1;
        L->ids = nv;
        L->cap = cap;
    }
    L->ids[L->n++] = copy_id;
    if (!L->quiet)
        fprintf(stderr, "  keep %ld|%s\n  drop %ld|%s\n", keep_id, keep_rel, copy_id, copy_rel);
    return 0;
}

/* Confirm a destructive action: read a line from stdin, return 1 only on y/yes.
 * AIS is append-only by default, so removing anything needs an explicit yes. */
static int confirm(const char *prompt)
{
    const char *ttypath = getenv("AIS_TTY");   /* a file overrides the terminal */
    char buf[16];
    FILE *tty;
    size_t n;

    /* The answer comes from the TERMINAL, not stdin (the seam
     * feed_import_interactive uses): stdin can be a redirected data file, whose
     * first line would then answer a destructive prompt. */
#ifdef _WIN32
    /* CONIN$ opens on an unattended console too (a CI job) and the read then
     * waits forever, so ask only where a person could answer. */
    tty = (ttypath != NULL || ais_console_present())
        ? fopen(ttypath != NULL ? ttypath : "CONIN$", "r") : NULL;
#else
    tty = fopen(ttypath != NULL ? ttypath : "/dev/tty", "r");
#endif
    if (tty == NULL) {
        /* No terminal to ask on. Exiting 0 would tell a script the work was
         * done, so say what is missing and fail. */
        fprintf(stderr, "no terminal to confirm on -- pass -y (or set AIS_TTY=FILE)\n");
        exit(2);
    }
    if (ttypath != NULL)
        /* The seam is never silent: with AIS_TTY left set in the environment, a
         * destructive command is confirmed by a file, and nothing on screen
         * would otherwise say that nobody was asked. */
        fprintf(stderr, "ais: reading the answer from AIS_TTY=%s, not a terminal\n",
                ttypath);
    fprintf(stderr, "%s [y/N] ", prompt);
    fflush(stderr);
    if (fgets(buf, sizeof(buf), tty) == NULL) {
        fclose(tty);
        fprintf(stderr, "\nno answer -- pass -y to confirm non-interactively\n");
        exit(2);
    }
    fclose(tty);
    n = strcspn(buf, "\r\n");
    buf[n] = '\0';
    /* Exactly "y" or "yes", never a prefix ("yolo" is not consent). */
    return (strcmp(buf, "y") == 0 || strcmp(buf, "Y") == 0 ||
            strcasecmp(buf, "yes") == 0);
}

/* The optional PORT operand of --serve (alone, or on --export/--sync). A TCP
 * port is 1..65535; anything else would truncate mod 65536 in htons and bind
 * somewhere the printed URL is not. Returns the port, or -1 having said why. */
static int serve_port(const char *arg, int dflt)
{
    int port;

    if (arg == NULL)
        return dflt;
    port = atoi(arg);
    if (port < 1 || port > 65535) {
        fprintf(stderr, "ais: --serve: PORT must be 1..65535, not '%s'\n", arg);
        return -1;
    }
    return port;
}

/* Is DIR already an index: does it hold the format stamp every open writes, or
 * a store (a legacy index from before the stamp)? */
static int ais_index_present(const char *dir)
{
    char path[AIS_PATH_MAX];

    if (snprintf(path, sizeof path, "%s/version", dir) >= (int)sizeof path)
        return 0;
    if (access(path, F_OK) == 0)
        return 1;
    if (snprintf(path, sizeof path, "%s/store", dir) >= (int)sizeof path)
        return 0;
    return access(path, F_OK) == 0;
}

/* ---- main --------------------------------------------------------------- */

/* At file scope (not in main) so hint_command_word can walk the same table the
 * parser uses: one list, never a stale copy. */
enum { OPT_HELP = 1000, OPT_VERSION, OPT_TOKEN, OPT_JUST, OPT_PURGE,
       CMD_FIND, CMD_ADD, CMD_DEL, CMD_DELKEY, CMD_DUMP, CMD_KEYS, CMD_STATS,
       CMD_COMPACT, CMD_INIT, CMD_IMPORT, CMD_IMPORTI, CMD_WHERE, CMD_SERVE, CMD_PROJECT,
       CMD_DOC, CMD_TIMELINE, CMD_TAGS, CMD_DEFAULT, CMD_UPDATE, CMD_SET, CMD_UNTAG,
       CMD_SWITCH, CMD_INDEXES, CMD_FORGET, CMD_EXPORT, CMD_SYNC, CMD_SYNCFOLDER,
       CMD_DEDUPE, CMD_IMPORTBM, CMD_IMPORTKEEP, CMD_MCP, CMD_DUE, CMD_SYNONYM,
       CMD_DELSYNONYM };
static const struct option longopts[] = {
    { "index",       required_argument, NULL, 'f' },
    { "or",          no_argument,       NULL, 'o' },
    { "debug",       no_argument,       NULL, 'd' },
    { "yes",         no_argument,       NULL, 'y' },
    { "interactive", no_argument,       NULL, 'i' },
    { "encrypt",     no_argument,       NULL, 'e' },
    { "value",       required_argument, NULL, 'v' },
    { "key",         required_argument, NULL, 'k' },
    { "project",     no_argument,       NULL, CMD_PROJECT },
    { "default",     no_argument,       NULL, CMD_DEFAULT },
    { "switch",      no_argument,       NULL, CMD_SWITCH },
    { "indexes",     no_argument,       NULL, CMD_INDEXES },
    { "forget",      no_argument,       NULL, CMD_FORGET },
    { "help",        no_argument,       NULL, OPT_HELP },
    { "version",     no_argument,       NULL, OPT_VERSION },
    { "find",        no_argument,       NULL, CMD_FIND },
    { "add",         no_argument,       NULL, CMD_ADD },
    { "update",      no_argument,       NULL, CMD_UPDATE },
    { "set",         no_argument,       NULL, CMD_SET },
    { "del",         no_argument,       NULL, CMD_DEL },
    { "del-key",     no_argument,       NULL, CMD_DELKEY },   /* alias, kept forever */
    { "del-under",   no_argument,       NULL, CMD_DELKEY },
    { "dedupe-docs", no_argument,       NULL, CMD_DEDUPE },
    { "untag",       no_argument,       NULL, CMD_UNTAG },
    { "synonym",     no_argument,       NULL, CMD_SYNONYM },
    { "del-synonym", no_argument,       NULL, CMD_DELSYNONYM },
    { "dump",        no_argument,       NULL, CMD_DUMP },
    { "keys",        no_argument,       NULL, CMD_KEYS },
    { "tags",        no_argument,       NULL, CMD_TAGS },
    { "timeline",    no_argument,       NULL, CMD_TIMELINE },
    { "due",         no_argument,       NULL, CMD_DUE },
    { "stats",       no_argument,       NULL, CMD_STATS },
    { "compact",     no_argument,       NULL, CMD_COMPACT },
    { "forget-deleted", no_argument,    NULL, OPT_PURGE },
    { "init",        no_argument,       NULL, CMD_INIT },
    { "import",      no_argument,       NULL, CMD_IMPORT },
    { "import-interactively", no_argument, NULL, CMD_IMPORTI },
    { "import-bookmarks", no_argument,  NULL, CMD_IMPORTBM },
    { "import-keep", no_argument,       NULL, CMD_IMPORTKEEP },
    { "export",      no_argument,       NULL, CMD_EXPORT },
    { "sync",        no_argument,       NULL, CMD_SYNC },
    { "sync-folder", no_argument,       NULL, CMD_SYNCFOLDER },
    { "where",       no_argument,       NULL, CMD_WHERE },
    { "serve",       no_argument,       NULL, CMD_SERVE },
    { "mcp",         no_argument,       NULL, CMD_MCP },
    { "token",       required_argument, NULL, OPT_TOKEN },
    { "just",        required_argument, NULL, OPT_JUST },   /* --sync for one tag; a name no
                                                               * existing abbreviation reaches */
    { "doc",         no_argument,       NULL, CMD_DOC },
    { NULL, 0, NULL, 0 }
};

/* A recall that matched nothing, where the one bare key names a long option
 * (`ais dump`, `ais find x`): the user forgot the '--'. Say so, on stderr, only
 * at a terminal -- a script grepping stdout sees nothing new. Derived from
 * longopts[] (val >= OPT_HELP: the words reachable only as --word). */
static void hint_command_word(const char *key)
{
    int i;

    if (!isatty(STDERR_FILENO))
        return;
    for (i = 0; longopts[i].name != NULL; i++)
        if (longopts[i].val >= OPT_HELP && strcmp(longopts[i].name, key) == 0) {
            fprintf(stderr, "no records under '%s'; the command is --%s\n",
                    key, key);
            return;
        }
}

int main(int argc, char **argv)
{
    const char *dir = NULL;
    const char *project_arg = NULL;
    const char *values[AIS_KEYS_MAX];
    const char *exkeys[AIS_KEYS_MAX];
    int nval = 0, nexk = 0;
    ais_mode mode = AIS_AND;
    int assume_yes = 0, interactive = 0, project_given = 0, create = 0, encrypt = 0;
    int cmd = 0, serve_flag = 0;
    int index_step = 1;                /* which ais_locate step chose the index */
    /* Which long option spelled the command, from getopt itself: scanning argv
     * for "--del-key" misfires on a KEY named that and misses getopt's own
     * unambiguous abbreviations ("--del-k"). */
    const char *cmd_spelling = "";
    int purge_deletes = 0;             /* --forget-deleted, a modifier on --compact */
    int li = -1;
    const char *token_arg = NULL;
    const char *just_arg = NULL;          /* --just TAG: --sync for the records under one tag */
    char project[AIS_KEY_MAX];
    char keys[AIS_LINE_MAX], full[AIS_LINE_MAX];
    ais a;
    int c;

    /* -p is the per-call project override; --project (CMD_PROJECT) manages the
     * stored default. They are intentionally distinct. */
    while (li = -1, (c = getopt_long(argc, argv, "f:odhyiv:k:p:ce", longopts, &li)) != -1) {
        if (c >= OPT_HELP && li >= 0)          /* every long option code is >= OPT_HELP */
            cmd_spelling = longopts[li].name;
        switch (c) {
        case 'f': dir = optarg; break;
        case 'o': mode = AIS_OR; break;
        case 'd': ais_debug_flag = 1; break;
        case 'y': assume_yes = 1; break;
        case OPT_PURGE: purge_deletes = 1; break;
        case 'i': interactive = 1; break;
        case 'c': create = 1; break;
        case 'e': encrypt = 1; break;
        case 'v': if (nval >= AIS_KEYS_MAX) die("too many -v values");
                  values[nval++] = optarg; break;
        case 'k': if (nexk >= AIS_KEYS_MAX) die("too many -k keys");
                  exkeys[nexk++] = optarg; break;
        case 'p': project_arg = optarg; project_given = 1; break;
        case 'h': usage_short(stdout); return 0;
        case OPT_HELP:    usage_long(stdout);  return 0;
        case OPT_VERSION: printf("ais %s\n", AIS_VERSION); return 0;
        case OPT_TOKEN:   token_arg = optarg; break;
        case OPT_JUST:    just_arg = optarg; break;
        case CMD_SERVE:   serve_flag = 1; break;
        case CMD_FIND: case CMD_ADD: case CMD_DEL: case CMD_DELKEY:
        case CMD_DUMP: case CMD_KEYS: case CMD_STATS: case CMD_COMPACT:
        case CMD_INIT: case CMD_IMPORT: case CMD_IMPORTI: case CMD_EXPORT: case CMD_WHERE:
        case CMD_PROJECT: case CMD_DOC: case CMD_TIMELINE: case CMD_TAGS:
        case CMD_DEFAULT: case CMD_UPDATE: case CMD_SET: case CMD_UNTAG:
        case CMD_SWITCH: case CMD_INDEXES: case CMD_FORGET: case CMD_SYNC:
        case CMD_SYNCFOLDER: case CMD_DEDUPE: case CMD_IMPORTBM: case CMD_IMPORTKEEP:
        case CMD_MCP: case CMD_DUE: case CMD_SYNONYM: case CMD_DELSYNONYM:
            if (cmd != 0) die("only one command at a time");
            cmd = c;
            break;
        default:
            /* `ais --update 42 -venice` lands here on the 'v' of a detach key
             * typed without the '--'; one line that says what to type beats the
             * whole usage. optopt names the offending short option. */
            if (cmd == CMD_UPDATE && optopt != 0 && strchr("fvkp", optopt) == NULL) {
                fprintf(stderr, "ais: put -- before the first -KEY: ais --update ID -- -KEY\n");
                return 2;
            }
            if (cmd == CMD_TIMELINE && optopt >= '0' && optopt <= '9') {
                fprintf(stderr, "ais: --timeline N is a count from 1 to %d\n", AIS_TL_MAX);
                return 2;
            }
            usage_short(stderr);
            return 2;
        }
    }

    /* --serve is a command on its own (web GUI) and also a modifier of --export
     * and --sync (serve the merge stream over the LAN). */
    if (serve_flag) {
        if (cmd == 0) cmd = CMD_SERVE;            /* --serve alone -> web GUI */
        else if (cmd != CMD_EXPORT && cmd != CMD_SYNC)
            die("--serve combines only with --export or --sync (or alone for the web GUI)");
    }
    if (token_arg != NULL && !((cmd == CMD_IMPORT || cmd == CMD_SYNC) && optind < argc))
        die("--token is used with: ais --import <url> --token T  (or ais --sync <url> --token T)");
    /* exit 2, as a refused ID is: a bad argument, nothing was attempted */
    if (just_arg != NULL && cmd != CMD_SYNC) {
        fprintf(stderr, "ais: --just is used with --sync: ais --sync --serve --just TAG"
                        "  (or ais --sync <url> --token T --just TAG)\n");
        return 2;
    }
    if (just_arg != NULL && !ais_scope_key_ok(just_arg)) {
        fprintf(stderr, "ais: --just takes one tag of at most 255 bytes: no blank, comma or '|',\n"
                        "     no leading '-', and not a due: tag\n");
        return 2;
    }

    /* nothing asked for at all */
    if (cmd == 0 && nval == 0 && !interactive && !encrypt &&
        optind >= argc && nexk == 0) {
        usage_short(stderr);
#ifdef _WIN32
        /* Double-clicked in Explorer: the console is ours and would close with
         * us before the text could be read. Hold it, and name the GUI. */
        if (ais_console_own()) {
            fputs("\nThis is the command line. For the window, open AIS from the Start"
                  " menu, or double-click ais-gui.exe.\nPress Enter to close.\n", stderr);
            getchar();
        }
#endif
        return 2;
    }

    /* resolve the index (--init without -f targets a fresh .ais here), keeping
     * WHICH precedence step chose it: --mcp refuses step 2, the .ais found by
     * walking up, and serves only an index the user named. */
    {
        static char resolved[AIS_PATH_MAX];
        if (cmd == CMD_INIT && (dir == NULL || dir[0] == '\0')) {
            snprintf(resolved, sizeof(resolved), ".ais");
            dir = resolved;
        } else if (ais_locate_how(dir, resolved, sizeof(resolved), &index_step) != 0) {
            die("cannot determine an index location (use -f DIR)");
        } else {
            /* -f names an index that must already exist; creating one is
             * --init's job. Silently minting a directory here turns a typo
             * into an empty index that recalls nothing. */
            if (dir != NULL && cmd != CMD_INIT && access(resolved, F_OK) != 0)
                die("no index at '%s' (create one: ais --init -f %s)",
                    resolved, resolved);
            dir = resolved;
        }
        if (cmd == CMD_INIT && ais_index_present(dir)) {
            /* Already an index: say so and touch nothing, not even the format
             * stamp an open would rewrite. */
            fprintf(stderr, "ais: already an AIS index: %s\n", dir);
            return 0;
        }
    }

    if (ais_open(&a, dir) != 0) {
        /* Name the actual cause when it is the path: -f into a directory that
         * does not exist fails on mkdir of the index, not on the lock. */
        char parent[AIS_PATH_MAX];
        char *slash;
        snprintf(parent, sizeof parent, "%s", dir);
        slash = strrchr(parent, '/');
        if (slash != NULL && slash != parent)
            *slash = '\0';
        else
            snprintf(parent, sizeof parent, ".");
        if (access(parent, F_OK) != 0)
            die("cannot open index '%s': no directory '%s'", dir, parent);
        die("cannot open index '%s' (in use, or unwritable)", dir);
    }
    /* A delete arriving from a peer retires payloads here too; dispose of them
     * the same way a local --del does. */
    ais_on_discard(&a, ais_doc_discard_cb, a.dir);

    resolve_project(&a, project_arg, project_given, project, sizeof(project));

    /* ---- commands (--CMD); operands are the bare args, values via -v ---- */
    if (cmd != 0) {
        int rc = 0;    /* 1 = nothing matched or nothing was done (grep semantics) */
        switch (cmd) {
        case CMD_DUMP:  ais_dump(&a, stdout); break;
        case CMD_KEYS:  if (ais_keys(&a, print_key, stdout) < 0) die("keys failed"); break;
        case CMD_TAGS:
            if (optind < argc) {          /* --tags PREFIX: the busiest keys starting so;
                                           * -1 is a PREFIX no key can start with: nothing */
                ais_tags_prefix(&a, argv[optind], AIS_TAGS_PREFIX_MAX, print_tag, stdout);
            } else if (ais_tags(&a, print_tag, stdout) < 0)
                die("tags failed");
            break;
        case CMD_TIMELINE: {
            int lim = 0;                                   /* optional N */
            if (optind < argc) {
                char *end;
                long n = strtol(argv[optind], &end, 10);
                if (end == argv[optind] || *end != '\0' || n < 1) {
                    fprintf(stderr, "ais: --timeline N is a count from 1 to %d, not '%s'\n",
                            AIS_TL_MAX, argv[optind]);
                    ais_close(&a);
                    return 2;
                }
                lim = (n > AIS_TL_MAX) ? AIS_TL_MAX : (int)n;
            }
            due_hint(&a);
            if (ais_timeline(&a, 0, lim, "", "", print_tl, stdout) < 0) die("timeline failed");
            break;
        }
        case CMD_DUE: {                       /* the records whose due: key has elapsed */
            struct due_out o = { stdout, 0 };
            if (ais_due(&a, NULL, due_tl, &o) < 0) die("due failed");
            if (o.n == 0) rc = 1;             /* nothing due, like grep */
            break;
        }
        case CMD_STATS: if (ais_stats(&a, stdout) != 0) die("stats failed"); break;
        case CMD_WHERE: printf("%s\n", dir); break;
        case CMD_INIT:  printf("initialized AIS index: %s\n", dir); break;
        case CMD_IMPORT:
            if (optind < argc) {                  /* ais --import <url> --token T : pull over LAN */
                if (sync_pull_url(&a, argv[optind], token_arg, 120, 0) != 0) { ais_close(&a); return 1; }
            } else if (feed_import(&a) != 0) {    /* ais --import : merge stdin */
                ais_close(&a);
                return 1;
            }
            break;
        case CMD_IMPORTI: feed_import_interactive(&a); break;
        case CMD_IMPORTBM:                    /* a bookmarks HTML, or a links CSV (Pocket...) */
            if (optind >= argc)
                die("--import-bookmarks needs the bookmarks HTML or the links CSV file");
            if (import_bookmarks(&a, argv[optind]) == 0)
                rc = 1;                       /* nothing imported */
            break;
        case CMD_IMPORTKEEP:                  /* an extracted Takeout Keep folder */
            if (optind >= argc)
                die("--import-keep needs the extracted Takeout Keep folder");
            if (import_keep(&a, argv[optind]) == 0)
                rc = 1;                       /* nothing imported */
            break;
        case CMD_EXPORT:
            if (serve_flag) {                     /* ais --export --serve [PORT] : serve over LAN */
                int port = serve_port((optind < argc) ? argv[optind] : NULL, AIS_SYNC_PORT);
                if (port < 0) { ais_close(&a); return 2; }
                if (sync_serve_lan(&a, port, 120, 0) != 0) { ais_close(&a); return 1; }
            } else feed_export(&a, stdout);       /* ais --export : merge stream to stdout */
            break;
        case CMD_SYNC:                            /* symmetric: both sides converge in one round */
            if (serve_flag) {                     /* ais --sync --serve [PORT] : host */
                int port = serve_port((optind < argc) ? argv[optind] : NULL, AIS_SYNC_PORT);
                if (port < 0) { ais_close(&a); return 2; }
                if ((just_arg ? sync_serve_lan_tag(&a, port, 120, just_arg)
                              : sync_serve_lan(&a, port, 120, 1)) != 0) { ais_close(&a); return 1; }
            } else if (optind < argc) {           /* ais --sync <url> --token T : join */
                if ((just_arg ? sync_pull_url_tag(&a, argv[optind], token_arg, 120, just_arg)
                              : sync_pull_url(&a, argv[optind], token_arg, 120, 1)) != 0) { ais_close(&a); return 1; }
            } else {
                die("usage: ais --sync --serve [PORT]  |  ais --sync <url> --token TOKEN  (either with --just TAG)");
            }
            break;
        case CMD_SYNCFOLDER:                      /* one export+import pass over a shared folder */
            if (optind >= argc)
                die("usage: ais --sync-folder FOLDER  (a folder a mover like Syncthing keeps in sync)");
            {
                int frc = sync_folder_once_force(&a, argv[optind], assume_yes);
                int err = errno;
                if (frc != 0)
                    ais_close(&a);
                switch (frc) {
                case AIS_FOLDER_MISSING:
                    die("no such folder: %s\n"
                        "       create it first, or check the drive is plugged in.\n"
                        "       (ais will not create it: a typo would look like a\n"
                        "        working backup that never receives anything)",
                        argv[optind]);
                    break;
                case AIS_FOLDER_NOTDIR:
                    die("not a folder: %s", argv[optind]);
                    break;
                case AIS_FOLDER_STAT:
                    die("cannot read folder: %s: %s", argv[optind], strerror(err));
                    break;
                case AIS_FOLDER_STRANGER:
                    die("no device bundles in: %s\n"
                        "       we have synced with that folder before and it is empty now,\n"
                        "       so the drive may not be mounted, or it was emptied or replaced.\n"
                        "       check it, then pass -y to sync with it as it is now.",
                        argv[optind]);
                    break;
                case AIS_FOLDER_NOWRITE:
                    die("cannot write into: %s\n"
                        "       anything the folder had to offer was merged, but this\n"
                        "       device's own bundle could not be written -- the drive may be\n"
                        "       read-only or full, so the other devices will not see this one.",
                        argv[optind]);
                    break;
                case AIS_FOLDER_PEERNEW:
                    die("nothing could be read from: %s\n"
                        "       this device's own records were written there, but every\n"
                        "       bundle in that folder comes from a NEWER ais. Update this\n"
                        "       device: until you do, the other devices' records cannot\n"
                        "       arrive here.",
                        argv[optind]);
                    break;
                case AIS_FOLDER_UNREADABLE:
                    die("nothing could be read from: %s\n"
                        "       this device's own records were written there, but the other\n"
                        "       bundles are damaged or half-written. If another device is\n"
                        "       writing right now, run it again in a moment.",
                        argv[optind]);
                    break;
                case 0: break;
                default: die("folder sync failed"); break;
                }
            }
            printf("synced folder: %s\n", argv[optind]);
            break;
        case CMD_FIND: {
            long nf;
            if (optind >= argc) die("--find needs TEXT");
            nf = ais_find(&a, argv[optind], stdout);
            if (nf < 0) die("find failed");
            if (nf == 0) rc = 1;                  /* no match, like grep */
            break;
        }
        case CMD_ADD: {
            long id; int j;
            if (optind >= argc) die("--add needs an ID");
            if (nval == 0) die("--add needs at least one -v VALUE");
            id = id_operand("add", argv[optind]);
            if (id < 0) { ais_close(&a); return 2; }
            for (j = 0; j < nval; j++) {
                int arc = ais_add(&a, id, values[j]);
                if (arc == -2)
                    die("--add: another record already holds '%s'\n"
                        "       a value names one record here, so it cannot appear twice",
                        values[j]);
                if (arc != 0)
                    die("--add: no record id %ld", id);
            }
            break;
        }
        /* Replace ONE of a record's values in place, keeping the id, ts and keys.
         * The counterpart to --add: delete-and-recreate is not a substitute,
         * since a local re-add of any matching value resurrects the record
         * (ais_put_at, last-write-wins). */
        case CMD_SET: {
            long id;
            if (optind >= argc) die("--set needs an ID");
            if (nval != 2) die("--set needs -v OLD_VALUE -v NEW_VALUE");
            id = id_operand("set", argv[optind]);
            if (id < 0) { ais_close(&a); return 2; }
            /* Doc-aware: a multi-line NEW_VALUE goes to a fresh blob, editing a
             * document means OLD_VALUE is its "blobs/" path. The refusal below
             * names the likely cause, not a certain one. */
            switch (ais_set_value_text(&a, id, values[0], values[1], NULL, 0)) {
            case 0:  break;
            case -2: die("--set: record %ld unchanged: a record already holds '%s',\n"
                         "     this one as another link, or another record (a value is\n"
                         "     identity here; edit the holder, or --del it first)",
                         id, values[1]);
                     break;
            case -3: die("--set: record %ld unchanged: a DELETED record still holds '%s'\n"
                         "     until the next compaction; run: ais --compact", id, values[1]);
                     break;
            default: die("--set: record %ld unchanged (no such id, or no value '%s')",
                         id, values[0]);
            }
            break;
        }
        case CMD_UPDATE: {
            long id;
            if (optind >= argc) die("--update needs an ID");
            id = id_operand("update", argv[optind]);
            if (id < 0) { ais_close(&a); return 2; }
            /* keys after the ID; -key detaches. Leading-'-' keys need '--':
             *   ais --update 42 rome        (attach rome)
             *   ais --update 42 -- -venice  (detach venice) */
            if (collect_keys(argv, optind + 1, argc, exkeys, nexk, keys, sizeof(keys)) != 0)
                die("key list too long");
            if (keys[0] == '\0' && nval > 0) {
                /* `-venice` parsed as -v enice: the same slip the option parser
                 * catches for a letter that is not an option. */
                fprintf(stderr, "ais: put -- before the first -KEY: ais --update ID -- -KEY\n");
                ais_close(&a);
                return 2;
            }
            if (keys[0] == '\0')
                die("--update needs at least one key (KEY to add, -KEY to remove)");
            check_keys_len(keys);
            warn_due_keys(keys);
            if (ais_update(&a, id, keys) != 0)
                /* ais_update fails for several reasons -- unknown or deleted id,
                 * a key that would push the line past AIS_LINE_MAX, IO -- so
                 * this names the likely one, not a certain one. */
                die("--update: record %ld unchanged (no such live id, or the keys "
                    "would not fit on one line)", id);
            break;
        }
        case CMD_DEL: {
            long id, nlive = 0;
            int gone;
            if (optind >= argc) die("--del needs an ID");
            id = id_operand("del", argv[optind]);
            if (id < 0) { ais_close(&a); return 2; }
            /* ais_record reads the STORE, which still holds tombstoned lines
             * until compaction, so an already-deleted id is screened first. An
             * id with no live record is nothing to delete: say so and exit 1,
             * with or without -y, and never prompt over an empty manifest. */
            gone = tomb_contains(&a, id);
            if (gone < 0) die("--del: cannot read the tombstone log");
            if (!gone)
                ais_record(&a, id, count_link_cb, &nlive);
            if (nlive == 0) {
                fprintf(stderr, "ais: nothing to delete: no record %ld\n", id);
                ais_close(&a);
                return 1;
            }
            if (!assume_yes) {
                char p[64];
                /* SHOW the record before asking: an id is not something anyone
                 * recognises, so "Delete record 42?" alone gives the user
                 * nothing to check. */
                long nlink = 0;
                fprintf(stderr, "About to delete:\n");
                ais_record(&a, id, delkey_line_cb, &nlink);
                if (nlink > 1)
                    fprintf(stderr, "     (+%ld more link%s on this record)\n",
                            nlink - 1, nlink == 2 ? "" : "s");
                fprintf(stderr, "\n");
                snprintf(p, sizeof(p), "Permanently delete record %ld?", id);
                if (!confirm(p)) { fprintf(stderr, "aborted\n"); ais_close(&a); return 1; }
            }
            /* ais_del disposes of the payload itself, through the disposer
             * registered above -- and only once the delete has happened. */
            if (ais_del(&a, id) != 0) die("del failed");
            break;
        }
        case CMD_UNTAG: {
            /* The non-destructive counterpart to --del-under: records stay, they
             * just stop being filed under KEY. Reversible by re-tagging, so a
             * count and a plain y/N, not a manifest. */
            const char *key = (optind < argc) ? argv[optind]
                            : (nexk ? exkeys[0] : NULL);
            char p[AIS_KEY_MAX + 128];
            long n = 0;
            char *k1[1];
            if (key == NULL) die("--untag needs a KEY");
            k1[0] = (char *)key;
            if (ais_get(&a, k1, 1, AIS_AND, delkey_count_cb, &n) < 0)
                die("--untag: cannot read '%s'", key);
            if (n == 0) {
                fprintf(stderr, "nothing is filed under '%s'\n", key);
                rc = 1;                           /* nothing was done */
                break;
            }
            snprintf(p, sizeof(p),
                     "Remove the tag '%s' from %ld record%s? The records are kept.",
                     key, n, n == 1 ? "" : "s");
            if (assume_yes || confirm(p)) {
                long done = ais_untag_key(&a, key);
                if (done < 0) die("untag failed");
                printf("untagged %ld\n", done);
            } else { fprintf(stderr, "aborted\n"); ais_close(&a); return 1; }
            break;
        }
        case CMD_SYNONYM:
            rc = cmd_synonym(&a, exkeys, nexk, argv + optind, argc - optind);
            break;
        case CMD_DELSYNONYM: {
            const char *key = (optind < argc) ? argv[optind]
                            : (nexk ? exkeys[0] : NULL);
            if (key == NULL) die("--del-synonym needs a KEY");
            rc = ais_synonym_del(&a, key);
            if (rc < 0) die("--del-synonym: cannot write the synonyms");
            if (rc == 1) fprintf(stderr, "'%s' has no synonym\n", key);
            break;
        }
        case CMD_DELKEY: {
            const char *key = (optind < argc) ? argv[optind]
                            : (nexk ? exkeys[0] : NULL);
            char p[AIS_KEY_MAX + 128];
            long nprev = 0;              /* how many the manifest counted */
            /* --del-key keeps working forever, but reads like "remove the tag",
             * the one thing it does not do: say so once per use. */
            if (strcmp(cmd_spelling, "del-key") == 0)
                fprintf(stderr, "ais: --del-key is now --del-under "
                                "(it deletes the records, not the tag); "
                                "--untag removes just the tag\n");
            if (key == NULL) die("--%s needs a KEY", cmd_spelling);
            /* SHOW what is about to go before asking: this deletes whole records,
             * not just the key, and a record filed under several keys disappears
             * from all of them. Skipped under -y. */
            if (!assume_yes) {
                char *k1[1];
                struct delkey_preview pv;
                k1[0] = (char *)key;
                /* "--del-under" still reads like "remove the tag", so the header
                 * names the difference: the records go, from every key they are
                 * filed under, and here is what to type to untag instead. */
                fprintf(stderr, "--%s deletes RECORDS, not the tag.\n\n"
                                "Filed under '%s' -- all of these will be deleted, and\n"
                                "each disappears from every other key it is filed under too:\n\n",
                        cmd_spelling, key);
                pv.a = &a;
                pv.shown = 0;
                if (ais_get(&a, k1, 1, AIS_AND, delkey_show_cb, &pv) < 0)
                    die("--%s: cannot read '%s'", cmd_spelling, key);
                nprev = pv.shown;
                if (nprev == 0) {
                    fprintf(stderr, "nothing is filed under '%s'\n", key);
                    rc = 1;                       /* nothing was done */
                    break;
                }
                if (pv.shown > DELKEY_PREVIEW_MAX) {
                    struct syn_want w = { "", 1, 0 };
                    if (key_encode(key, w.enc, sizeof w.enc) == 0)
                        ais_synonyms(&a, syn_print, &w);
                    fprintf(stderr, "  ... and %ld more. To see them all%s: ais %s\n",
                            pv.shown - DELKEY_PREVIEW_MAX,
                            w.found ? ", and those of its synonyms" : "", key);
                }
                fprintf(stderr,
                    "\nTo remove the tag and KEEP the records: ais --untag %s\n\n",
                    key);
            }
            /* The count is repeated: with a long list the header has scrolled
             * off, and the prompt is the only line guaranteed to be on screen. */
            snprintf(p, sizeof(p), "Permanently delete %s %ld record%s filed under '%s'?",
                     nprev == 1 ? "this" : "these", nprev, nprev == 1 ? "" : "s", key);
            if (assume_yes || confirm(p)) {
                char *k1[1];
                long n;
                k1[0] = (char *)key;
                ais_get(&a, k1, 1, AIS_AND, shred_id_cb, &a);   /* shred encrypted blobs first */
                n = ais_del_key(&a, key);
                if (n < 0) die("del-key failed");
                printf("deleted %ld\n", n);
                if (n == 0) rc = 1;               /* -y on an unused key */
            } else { fprintf(stderr, "aborted\n"); ais_close(&a); return 1; }
            break;
        }
        case CMD_DEDUPE: {
            /* The copies a pre-0.3.20 sync clash minted (ROADMAP.md). The engine
             * reports them; showing and deleting is the CLI's, since two records
             * over identical bytes are two notes by design and only the user
             * can say these are not. Listed on stderr, as --del-under's manifest. */
            struct dedupe_list L;
            long n;
            L.ids = NULL; L.n = 0; L.cap = 0; L.quiet = assume_yes;
            n = ais_doc_copies(&a, dedupe_show_cb, &L);
            if (n < 0) die("--dedupe-docs: cannot read the documents");
            if (n == 0) {
                fprintf(stderr, "no document is a copy of another\n");
                free(L.ids);
                rc = 1;                           /* nothing to delete */
                break;
            }
            if (!assume_yes)
                fprintf(stderr, "\nA sync before v0.3.20 re-minted one document as X, X-1, X-1-1 on\n"
                                "every device. The first of each pair above stays; each copy goes,\n"
                                "from every key it is filed under. Run this on every device, then\n"
                                "sync: each numbered its own copies during its own import, so the\n"
                                "names differ and this delete cannot name another device's copy.\n"
                                "Until every device has run it, a copy can come back from one\n"
                                "that has not.\n\n");
            {
                char p[128];
                snprintf(p, sizeof p, "Permanently delete %s %ld cop%s?",
                         n == 1 ? "this" : "these", n, n == 1 ? "y" : "ies");
                if (assume_yes || confirm(p)) {
                    long i, done = 0;
                    for (i = 0; i < L.n; i++)
                        if (ais_del(&a, L.ids[i]) == 0)
                            done++;
                    printf("deleted %ld\n", done);
                } else { fprintf(stderr, "aborted\n"); free(L.ids); ais_close(&a); return 1; }
            }
            free(L.ids);
            break;
        }
        case CMD_COMPACT:
            if (purge_deletes) {
                /* Name the price before asking: a device that has not seen these
                 * deletions can send the records back. */
                if (!assume_yes) {
                    fprintf(stderr,
                        "This also FORGETS what was deleted.\n\n"
                        "Each deletion keeps working on this device, but stops being\n"
                        "something another device can be told about -- and stops being\n"
                        "something anyone holding your files could test a guess against.\n\n"
                        "Sync your other devices FIRST. A device that has not seen these\n"
                        "deletions can send those records back.\n\n");
                }
                if (assume_yes ||
                    confirm("Reclaim space and permanently forget what was deleted?")) {
                    if (ais_compact_purge(&a) != 0) die("compact failed");
                } else { fprintf(stderr, "aborted\n"); ais_close(&a); return 1; }
            } else if (assume_yes ||
                confirm("Compaction reclaims the space of deleted records. "
                        "The deletions themselves are kept. Proceed?")) {
                if (ais_compact(&a) != 0) die("compact failed");
            } else { fprintf(stderr, "aborted\n"); ais_close(&a); return 1; }
            printf("compacted: %ld records kept, %ld deleted dropped\n",
                   a.compact_kept, a.compact_dropped);
            break;
        case CMD_SERVE: {
            int port = serve_port((optind < argc) ? argv[optind] : NULL, 8765);
            if (port < 0) { ais_close(&a); return 2; }
            if (ais_serve(&a, port) != 0)
                die("serve: cannot bind 127.0.0.1:%d", port);
            break;
        }
        case CMD_MCP: {
            /* Read-only unless the one operand says otherwise: an agent gets
             * recall for free and has to be handed the write bit on purpose. */
            const char *mode = (optind < argc) ? argv[optind] : NULL;
            if (optind + 1 < argc || (mode != NULL && strcmp(mode, "rw") != 0)) {
                fprintf(stderr, "ais: --mcp takes no argument, or 'rw' to allow saving\n");
                ais_close(&a);
                return 2;                         /* a usage error, as the man page says */
            }
            /* Step 2 is the index nobody named. A cloned repository that ships
             * .ais/ would otherwise become the agent's memory, and its record
             * values would reach the model as tool output. Naming the index in
             * the client config is the permission, so -f is what serves one. */
            if (index_step == 2) {
                fprintf(stderr, "ais: --mcp does not serve an index found by walking up; "
                                "pass -f DIR to serve the project index at %s\n", dir);
                ais_close(&a);
                return 2;
            }
            /* An index named with -f is a project's or a group's, so the agent
             * chooses keys from the ones in use. The home index, the current
             * named index, and -f naming home are one person's: it asks. */
            {
                char home[AIS_PATH_MAX], rh[AIS_PATH_MAX], rd[AIS_PATH_MAX];
                int shared = index_step == 1;
                if (AIS_PATH_MAX < 4096)
                    shared = 0;          /* realpath needs a PATH_MAX buffer */
                if (shared && ais_home_path(home, sizeof home) == 0 &&
                    realpath(home, rh) != NULL && realpath(dir, rd) != NULL &&
                    strcmp(rh, rd) == 0)
                    shared = 0;
                ais_mcp(&a, mode != NULL, shared);
            }
            break;
        }
        case CMD_PROJECT:
            if (optind < argc) {              /* set (empty arg clears it) */
                if (write_project(&a, argv[optind]) != 0) die("project: cannot write");
                if (argv[optind][0] == '\0') printf("default project cleared\n");
                else printf("default project: %s\n", argv[optind]);
            } else {                          /* show */
                char cur[AIS_KEY_MAX];
                read_project(&a, cur, sizeof(cur));
                printf("%s\n", cur[0] != '\0' ? cur : "(no default project)");
            }
            break;
        case CMD_DEFAULT:
            if (optind < argc) {              /* set (empty arg clears it) */
                if (ais_default_set(argv[optind]) != 0)
                    die("default: cannot write ~/.ais/config");
                if (argv[optind][0] == '\0') printf("default index cleared\n");
                else printf("default index: %s\n", argv[optind]);
            } else {                          /* show */
                char cur[AIS_PATH_MAX];
                printf("%s\n", ais_default_get(cur, sizeof cur) == 1
                                   ? cur : "(no saved default; using ~/.ais)");
            }
            break;
        case CMD_SWITCH: {
            char path[AIS_PATH_MAX];
            if (optind >= argc) {                 /* no NAME -> show current */
                char cur[AIS_KEY_MAX];
                if (ais_current_get(cur, sizeof cur) == 1
                    && cur[0] != '\0' && strcmp(cur, "home") != 0) {
                    if (ais_index_path(cur, path, sizeof path) != 1)
                        snprintf(path, sizeof path, "(unregistered)");
                    printf("%s\t%s\n", cur, path);
                } else {
                    if (ais_home_path(path, sizeof path) != 0) die("no home dir");
                    printf("home\t%s\n", path);
                }
                break;
            }
            {
                const char *name = argv[optind];
                if (create) {                     /* -c: create a new index + switch */
                    ais nb;
                    char dir[AIS_PATH_MAX];
                    if (optind + 1 < argc) {
                        if (snprintf(dir, sizeof dir, "%s", argv[optind + 1]) >= (int)sizeof dir)
                            die("switch -c: DIR too long");
                    } else if (ais_index_default_dir(name, dir, sizeof dir) != 0) {
                        die("switch -c: cannot form a default dir for '%s'", name);
                    }
                    if (ais_index_add(name, dir) != 0)
                        die("switch -c: cannot register '%s' ('home' is reserved)", name);
                    if (ais_open(&nb, dir) != 0)
                        die("switch -c: cannot create index at %s", dir);
                    ais_close(&nb);
                    fprintf(stderr, "created index '%s' at %s\n", name, dir);
                } else if (strcmp(name, "home") != 0
                           && ais_index_path(name, path, sizeof path) != 1) {
                    die("switch: no index named '%s' "
                        "(create: ais --switch -c %s [DIR]; list: ais --indexes)", name, name);
                }
                if (ais_current_set(name) != 0)
                    die("switch: cannot set current to '%s'", name);
                printf("switched to %s\n", name);
            }
            break;
        }
        case CMD_INDEXES: {
            char cur[AIS_KEY_MAX], home[AIS_PATH_MAX];
            struct index_ctx ic;
            int cur_named = (ais_current_get(cur, sizeof cur) == 1
                             && cur[0] != '\0' && strcmp(cur, "home") != 0);
            if (ais_home_path(home, sizeof home) != 0) die("no home dir");
            printf("%c home\t%s\n", cur_named ? ' ' : '*', home);
            ic.cur = cur_named ? cur : "";
            if (ais_index_list(print_index, &ic) < 0) die("indexes failed");
            break;
        }
        case CMD_FORGET: {
            char cur[AIS_KEY_MAX];
            if (optind >= argc) die("--forget needs a NAME");
            if (ais_current_get(cur, sizeof cur) == 1 && strcmp(cur, argv[optind]) == 0)
                die("--forget: '%s' is the current index; switch away first", argv[optind]);
            if (ais_index_remove(argv[optind]) != 0)
                die("--forget: cannot remove '%s' ('home' is reserved)", argv[optind]);
            printf("forgot '%s' (its data dir was left untouched)\n", argv[optind]);
            break;
        }
        case CMD_DOC:
            if (collect_keys(argv, optind, argc, exkeys, nexk, keys, sizeof(keys)) != 0)
                die("key list too long");
            build_keys(project, keys, full, sizeof(full));
            warn_due_keys(full);
            if (encrypt)
                feed_encrypt_doc(&a, full);       /* mode 2: big encrypted note -> blob */
            else
                feed_doc(&a, full);
            break;
        }
        ais_close(&a);
        return rc;
    }

    /* ---- save (put mode): -v or -i ---- */
    if (nval > 0 || interactive || encrypt) {
        /* A key beginning '-' cannot be stored: '-key' is the DETACH operator in
         * this grammar (ais --update ID -KEY), and put shares the posting pass
         * with update, so such a token is dropped before it can emit a detach on
         * a brand-new record. Refuse loudly: `ais -v note -- -todo` would
         * otherwise store an untagged, unfindable record and exit 0. */
        {
            int ki;
            for (ki = optind; ki < argc; ki++)
                if (argv[ki][0] == '-' && argv[ki][1] != '\0')
                die("a key cannot begin with '-' (that is the detach operator): %s",
                    argv[ki]);
            for (ki = 0; ki < nexk; ki++)
                if (exkeys[ki][0] == '-' && exkeys[ki][1] != '\0')
                die("a key cannot begin with '-' (that is the detach operator): %s",
                    exkeys[ki]);
        }
        if (collect_keys(argv, optind, argc, exkeys, nexk, keys, sizeof(keys)) != 0)
            die("key list too long");
        build_keys(project, keys, full, sizeof(full));
        check_keys_len(full);                     /* before any branch writes */
        warn_due_keys(full);
        {
            int j;
            for (j = 0; j < nval; j++)
                if (strcmp(values[j], "-") != 0 && value_blank(values[j])) {
                    fprintf(stderr, "ais: needs a value with something in it\n");
                    ais_close(&a);
                    return 2;
                }
        }

        if (encrypt) {                            /* -e: store one value encrypted */
            if (full[0] == '\0')
                die("-e needs at least one KEY");
            if (nval >= 1 && strcmp(values[0], "-") != 0)
                die("-e: don't pass the secret via -v (it lands in ps and shell "
                    "history); omit -v to be prompted, or use -v - to read stdin");
            feed_encrypt(&a, full, nval == 1);    /* nval==1 means -v - (stdin) */
            ais_close(&a);
            return 0;
        }

        if (interactive) {
            feed_interactive(&a, full);
        } else if (nval == 1 && strcmp(values[0], "-") == 0) {
            feed_stdin(&a, full);                 /* values from stdin */
        } else {
            long id = ais_put(&a, full, values[0]);
            int j;
            if (id == -4)
                die("the record is saved, but the index could not be written, so no "
                    "key finds it yet.\n"
                    "       Run:  ais -f %s --compact   (it files it from the store)", dir);
            if (id < 0) die("put failed");
            for (j = 1; j < nval; j++)            /* extra -v = multi-link */
                if (ais_add(&a, id, values[j]) != 0) die("add failed");
            printf("%ld\n", id);
            /* A value already filed: the keys went onto its record. Said at a
             * terminal only, like the due hint, so stdout stays the id alone. */
            if (!a.put_created && isatty(STDERR_FILENO)) {
                if (full[0] != '\0')
                    fprintf(stderr, "added %s to record %ld\n", full, id);
                else
                    fprintf(stderr, "already saved as record %ld\n", id);
            }
        }
        ais_close(&a);
        return 0;
    }

    /* ---- recall (default): bare keys + -k, project NOT prepended ---- */
    if (collect_keys(argv, optind, argc, exkeys, nexk, keys, sizeof(keys)) != 0)
        die("key list too long");
    {
        char *kv[AIS_KEYS_MAX];
        int nk = 0;
        char *tok, *save;
        for (tok = strtok_r(keys, " ", &save); tok != NULL && nk < AIS_KEYS_MAX;
             tok = strtok_r(NULL, " ", &save))
            kv[nk++] = tok;
        int rfail = 0;
        if (nk == 0) { usage_short(stderr); ais_close(&a); return 2; }
        due_hint(&a);
        if (do_get(&a, kv, nk, mode, &rfail) == 0) {
            hint_command_word(kv[0]);   /* `ais dump` was probably `ais --dump` */
            ais_close(&a);
            return 1;                   /* no match, like grep */
        }
        if (rfail) {                    /* matched, but a secret stayed sealed */
            ais_close(&a);
            return 1;
        }
    }

    ais_close(&a);
    return 0;
}

#endif /* UNIT_TEST */
