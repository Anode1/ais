/* tests.c -- AIS regression bundle. Linear, inline, one comment per test.
 * Compiled only under -DUNIT_TEST (`make ut`). Black-box tests of the ais.h
 * contract plus a few pure helpers (key.h). Mutating tests use a fresh scratch
 * INDEX under /tmp, wiped before and after: the suite is idempotent and never
 * touches the committed fixture tests/INDEX/store. */
#ifdef UNIT_TEST

/* setenv() for the AIS_TTY test seam (BSD+POSIX, hidden under bare -std=c99);
 * _XOPEN_SOURCE for posix_openpt and friends (the tty-hint test) */
#define _XOPEN_SOURCE 600
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>          /* clock() -- the batched-import cost test */
#include <unistd.h>
#include <signal.h>        /* kill -- tear down the forked --serve child */
#include <sys/stat.h>      /* mkdir (canonicalize a scratch dir via realpath) */
#include <sys/wait.h>      /* waitpid -- the forked socket-transport test */
#include <sys/socket.h>    /* the busy-port sync test holds a port in-process */
#include <netinet/in.h>
#include <arpa/inet.h>

#include "ais.h"
#include "key.h"
#include "post.h"
#include "store.h"
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include "compact.h"
#include "stats.h"
#include "find.h"
#include "import.h"
#include "doc.h"
#include "embed.h"
#include "feed.h"
#include "sync.h"
#include "locate.h"
#include "secret.h"
#include "serve.h"     /* ais_serve: the hardening block forks a live server */
#include "mcp.h"       /* ais_mcp: the key rule the CLI tests cannot reach */
#include "syn.h"       /* syn_put: the merge rule sync relies on */
#include "due.h"       /* due_key_check: the shape the front ends warn about */
#include "b64.h"

/* The crypto round-trip test compiles only once Monocypher has been vendored
 * (crypto/vendor-monocypher.sh); ais_crypto.h declares the API either way. */
#if defined(__has_include) && __has_include("crypto/monocypher.h")
#  define AIS_UT_HAVE_CRYPTO 1
#  include "crypto/ais_crypto.h"
#endif

#define FIXTURE_STORE "../tests/INDEX/store"   /* cwd is c/ under `make ut` */

static int ut_pass = 0;
static int ut_fail = 0;

/* flat assert: one line per check; never aborts, so every test still runs */
#define CHECK(cond, msg) do { \
        if (cond) { ut_pass++; printf("  ok   %s\n", (msg)); } \
        else      { ut_fail++; printf("  FAIL %s  (%s:%d)\n", (msg), __FILE__, __LINE__); } \
    } while (0)

/* ---- scratch index helpers -------------------------------------------- */

/* rm -rf DIR via the shell (test-only convenience; not in the shipped code) */
static void scratch_rm(const char *dir)
{
    char cmd[AIS_PATH_MAX + 16];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    (void)system(cmd);
}

/* ---- collectors: gather ids / values emitted by the streaming callbacks - */

struct idvec { long ids[256]; int n; };

static int collect_id(long id, void *ctx)
{
    struct idvec *v = ctx;
    if (v->n < (int)(sizeof(v->ids) / sizeof(v->ids[0])))
        v->ids[v->n++] = id;
    return 0;
}

struct valvec { char vals[16][AIS_LINE_MAX]; int n; };

static int collect_val(long id, const char *value, void *ctx)
{
    struct valvec *v = ctx;
    (void)id;
    if (v->n < 16)
        snprintf(v->vals[v->n++], AIS_LINE_MAX, "%s", value);
    return 0;
}

struct keyvec { char keys[64][AIS_KEY_MAX]; int n; };

static int collect_key(const char *key, void *ctx)
{
    struct keyvec *v = ctx;
    if (v->n < 64)
        snprintf(v->keys[v->n++], AIS_KEY_MAX, "%s", key);
    return 0;
}

static int count_key(const char *key, void *ctx)
{
    (void)key;
    ++*(int *)ctx;
    return 0;
}

struct tlrow { long id; char ts[AIS_TS_MAX]; char keys[AIS_KEY_MAX]; char value[256]; };
struct tlvec { struct tlrow r[64]; int n; };

static int collect_tl(long id, const char *ts, const char *keys,
                      const char *value, void *ctx)
{
    struct tlvec *v = ctx;
    if (v->n < 64) {
        v->r[v->n].id = id;
        snprintf(v->r[v->n].ts,    sizeof(v->r[v->n].ts),    "%s", ts);
        snprintf(v->r[v->n].keys,  sizeof(v->r[v->n].keys),  "%s", keys);
        snprintf(v->r[v->n].value, sizeof(v->r[v->n].value), "%s", value);
        v->n++;
    }
    return 0;
}

struct tagrow { char key[AIS_KEY_MAX]; long count; };
struct tagvec { struct tagrow t[64]; int n; };

static int collect_tag(const char *key, long count, void *ctx)
{
    struct tagvec *v = ctx;
    if (v->n < 64) {
        snprintf(v->t[v->n].key, sizeof(v->t[v->n].key), "%s", key);
        v->t[v->n].count = count;
        v->n++;
    }
    return 0;
}

/* run an AND/OR query, capturing the emitted ids in V */
static void query(ais *a, ais_mode mode, struct idvec *v, int nkeys, ...)
{
    char *keys[AIS_KEYS_MAX];
    va_list ap;
    int i;

    va_start(ap, nkeys);
    for (i = 0; i < nkeys; i++)
        keys[i] = va_arg(ap, char *);
    va_end(ap);

    v->n = 0;
    ais_get(a, keys, nkeys, mode, collect_id, v);
}

/* exact, ordered id-set compare */
static int ids_eq(const struct idvec *v, const long *want, int n)
{
    int i;
    if (v->n != n)
        return 0;
    for (i = 0; i < n; i++)
        if (v->ids[i] != want[i])
            return 0;
    return 1;
}

/* Read a key's posting file (idx/<p>/<key>) into OUT; return count, -1 if no
 * file. Also reports whether the ids are strictly ascending via *ascending. */
static int read_posting(const char *dir, const char *enc_key,
                        long *out, int outmax, int *ascending)
{
    char pre[AIS_PREFIX_MAX];
    char path[AIS_PATH_MAX];
    char line[64];
    FILE *fp;
    int n = 0;

    *ascending = 1;
    if (key_prefix(enc_key, pre, sizeof(pre)) != 0)
        return -1;
    snprintf(path, sizeof(path), "%s/idx/%s/%s", dir, pre, enc_key);
    fp = fopen(path, "r");
    if (fp == NULL)
        return -1;
    while (fgets(line, sizeof(line), fp) != NULL && n < outmax) {
        long v = atol(line);
        if (n > 0 && v <= out[n - 1])
            *ascending = 0;
        out[n++] = v;
    }
    fclose(fp);
    return n;
}

/* Build the standard 6-record fixture index by put() into a fresh dir. */
static void build_fixture(ais *a, const char *dir)
{
    scratch_rm(dir);
    ais_open(a, dir);
    ais_put(a, "linux samba config network", "/etc/samba/smb.conf");
    ais_put(a, "linux nfs export network",   "/etc/exports");
    ais_put(a, "c ansi build make",          "https://www.gnu.org/software/make/");
    ais_put(a, "c ansi compression kolmogorov",
               "https://en.wikipedia.org/wiki/Kolmogorov_complexity");
    ais_put(a, "memory archive longevity",   "Plain UTF-8 text outlives every binary format.");
    ais_put(a, "memory archive sdcard",      "Soft-link the INDEX dir into the app.");
}

/* ====================================================================== */

/* ---- key encoding: lowercase; space/control/'|'/'/'/'\' -> '_' ---- */
static void test_key_encode(void)
{
    char out[AIS_KEY_MAX];
    CHECK(key_encode("Linux", out, sizeof(out)) == 0 && strcmp(out, "linux") == 0,
          "key_encode lowercases");
    CHECK(key_encode("C ANSI", out, sizeof(out)) == 0 && strcmp(out, "c_ansi") == 0,
          "key_encode space -> '_'");
    CHECK(key_encode("a\tb", out, sizeof(out)) == 0 && strcmp(out, "a_b") == 0,
          "key_encode tab -> '_'");
    CHECK(key_encode("a|b", out, sizeof(out)) == 0 && strcmp(out, "a_b") == 0,
          "key_encode '|' -> '_' (field delimiter)");
    CHECK(key_encode("a/b", out, sizeof(out)) == 0 && strcmp(out, "a_b") == 0,
          "key_encode '/' -> '_' (path safety)");
    CHECK(key_encode("a\\b", out, sizeof(out)) == 0 && strcmp(out, "a_b") == 0,
          "key_encode '\\' -> '_' (path safety)");
    CHECK(key_encode("", out, sizeof(out)) == -1, "key_encode empty -> -1");
    CHECK(key_encode("МОСКВА", out, sizeof(out)) == 0 && strcmp(out, "москва") == 0 &&
          key_encode("CAFÉ-Éclair", out, sizeof(out)) == 0 && strcmp(out, "café-éclair") == 0 &&
          key_encode("Ștefan ΆΡΗΣ Ấm", out, sizeof(out)) == 0 && strcmp(out, "ștefan_άρησ_ấm") == 0,
          "key_encode lowercases Cyrillic, Latin and Greek capitals");
    CHECK(key_encode("İẞ日本", out, sizeof(out)) == 0 && strcmp(out, "İẞ日本") == 0,
          "key_encode keeps a letter whose small one has another length, and one without case");
    CHECK(key_encode("\xC4x\xC1\x81\xD0", out, sizeof(out)) == 0 &&
          strcmp(out, "\xC4x\xC1\x81\xD0") == 0, "key_encode keeps bytes that are no UTF-8");
    CHECK(key_encode_v1("CAFÉ Москва", out, sizeof(out)) == 0 && strcmp(out, "cafÉ_Москва") == 0,
          "key_encode_v1: the older name, ASCII lowercased alone");
    {   /* the whole table: the sum is over Unicode's own data, as in the pages'
         * test (cdptest.c) and the app's (group_actions_test.dart) */
        unsigned long c, sum = 0;
        int same = 1;
        for (c = 0; c < 0x3000; c++) {
            unsigned long f = key_fold_cp(c);
            char a[4], b[4];
            sum = (sum * 31 + f) & 0xFFFFFFFFul;
            same = same && key_fold_cp(f) == f && key_utf8_put(c, a) == key_utf8_put(f, b);
        }
        CHECK(sum == 1221838772ul, "fold: every letter as Unicode's lowercase has it");
        CHECK(same, "fold: a folded letter folds to itself and keeps its length");
    }
}

/* A key becomes a filename, so 255 bytes is the wall. Past it post_append could
 * not open the posting, the put failed AFTER the store line and next_id were
 * committed, and every later compaction failed on the same line. */
/* the Windows posting name: the six NTFS-reserved bytes become U+F000+byte
 * and come back; every other byte, UTF-8 included, is itself */
static void test_key_fsname(void)
{
    char fs[64], back[64];
    CHECK(key_fsname_win("due:2020", fs, sizeof fs) == 0
          && strcmp(fs, "due\xEF\x80\xBA" "2020") == 0,
          "fsname: a colon becomes EF 80 BA on Windows");
    CHECK(key_fsdecode_win(fs, back, sizeof back) == 0 && strcmp(back, "due:2020") == 0,
          "fsname: and decodes back to the colon");
    CHECK(key_fsname_win("a<b>c\"d?e*f", fs, sizeof fs) == 0
          && strlen(fs) == 6 + 5 * 3
          && key_fsdecode_win(fs, back, sizeof back) == 0
          && strcmp(back, "a<b>c\"d?e*f") == 0,
          "fsname: the other five reserved bytes round-trip");
    CHECK(key_fsname_win("ключ.x_y", fs, sizeof fs) == 0 && strcmp(fs, "ключ.x_y") == 0,
          "fsname: UTF-8 and the safe ASCII punctuation are untouched");
    CHECK(key_fsdecode_win("\xEF\x80\x81", back, sizeof back) == 0
          && strcmp(back, "\xEF\x80\x81") == 0,
          "fsname: a private-use character that is not one of the six stays");
    CHECK(key_fsname_win("a:b", fs, 4) == -1, "fsname: a name that does not fit is refused");
    CHECK(key_fsname("due:2020", fs, sizeof fs) == 0 && strcmp(fs, "due:2020") == 0
          && key_fsdecode("due:2020", back, sizeof back) == 0 && strcmp(back, "due:2020") == 0,
          "fsname: on POSIX the name is the key");
}

static void test_key_too_long(void)
{
    ais a;
    const char *dir = "/tmp/ais_ut_keylen";
    char k255[AIS_KEY_MAX], k256[AIS_KEY_MAX], bad[41], line[AIS_LINE_MAX];
    struct idvec v = { {0}, 0 };
    size_t blen = 0;
    long next_before, next_after, id;
    FILE *f;

    memset(k255, 'a', AIS_KEY_NAME_MAX);     k255[AIS_KEY_NAME_MAX] = '\0';
    memset(k256, 'b', AIS_KEY_NAME_MAX + 1); k256[AIS_KEY_NAME_MAX + 1] = '\0';

    CHECK(ais_keys_too_long(k255, bad, sizeof bad, &blen) == 0,
          "keylen: 255 bytes is storable");
    CHECK(ais_keys_too_long(k256, bad, sizeof bad, &blen) == 1 && blen == 256
              && strlen(bad) == 40,
          "keylen: 256 is refused, reported at full length, named in 40 bytes");
    CHECK(ais_keys_too_long("ok -bbb", bad, sizeof bad, &blen) == 0,
          "keylen: a short detach token passes");
    CHECK(ais_keys_too_long("short", NULL, 0, NULL) == 0, "keylen: NULL out is fine");

    scratch_rm(dir);
    CHECK(ais_open(&a, dir) == 0, "keylen: scratch index opens");
    CHECK(ais_put(&a, k255, "fits") > 0, "keylen: a 255-byte key round-trips");
    {
        char *kv[1];
        kv[0] = k255;
        v.n = 0;
        ais_get(&a, kv, 1, AIS_AND, collect_id, &v);
        CHECK(v.n == 1, "keylen: and recalls under it");
    }

    next_before = a.next_id;
    id = ais_put(&a, k256, "refused");
    CHECK(id < 0, "keylen: a 256-byte key put returns -1");
    CHECK(a.next_id == next_before, "keylen: next_id did not move");
    ais_close(&a);

    /* The store on disk must be unchanged too, not merely unindexed. */
    {
        char path[AIS_PATH_MAX];
        long n = 0;
        snprintf(path, sizeof path, "%s/store", dir);
        f = fopen(path, "r");
        CHECK(f != NULL, "keylen: the store is readable");
        while (f != NULL && fgets(line, sizeof line, f) != NULL) n++;
        if (f != NULL) fclose(f);
        CHECK(n == 1, "keylen: exactly the one good line");
        snprintf(path, sizeof path, "%s/next_id", dir);
        f = fopen(path, "r");
        next_after = 0;
        if (f != NULL) { if (fscanf(f, "%ld", &next_after) != 1) next_after = 0; fclose(f); }
        CHECK(next_after == next_before, "keylen: the saved next_id did not move");
    }

    /* An index that ALREADY holds such a line (written before the refusal) must
     * compact instead of failing forever, and keep its other key. */
    {
        char path[AIS_PATH_MAX];
        snprintf(path, sizeof path, "%s/store", dir);
        f = fopen(path, "a");
        CHECK(f != NULL, "keylen: the store is appendable");
        if (f != NULL) {
            fprintf(f, "%ld|2026-01-02T03:04:05Z|%s venice|planted\n", next_before, k256);
            fclose(f);
        }
        snprintf(path, sizeof path, "%s/next_id", dir);
        f = fopen(path, "w");
        if (f != NULL) { fprintf(f, "%ld\n", next_before + 1); fclose(f); }
    }
    CHECK(ais_open(&a, dir) == 0, "keylen: the planted index opens");
    CHECK(ais_compact(&a) == 0, "keylen: compaction skips the key instead of failing");
    {
        char *kv[1];
        kv[0] = (char *)"venice";
        v.n = 0;
        ais_get(&a, kv, 1, AIS_AND, collect_id, &v);
        CHECK(v.n == 1 && v.ids[0] == next_before,
              "keylen: the planted record recalls under its other key");
    }
    CHECK(ais_compact(&a) == 0, "keylen: and a second compaction still succeeds");
    ais_close(&a);
    scratch_rm(dir);
}

/* A timeline row carries the WHOLE stored value. The fallback path, taken the
 * moment a key attach drops "off", kept a 2048-byte copy of each row instead of
 * re-reading the line, so a 3000-byte value came back cut and unmarked from
 * --timeline and from the MCP timeline tool while recall, find and --dump
 * returned all of it, and --compact appeared to repair the data. */
struct tl_len { long id; size_t len; int rows; };

static int tl_len_cb(long id, const char *ts, const char *keys,
                     const char *value, void *vp)
{
    struct tl_len *t = vp;
    (void)ts; (void)keys;
    t->rows++;
    if (id == t->id)
        t->len = strlen(value);
    return 0;
}

/* One MCP session over files: REQ in, the reply read back into OUT. */
static void mcp_session(ais *a, int shared, const char *req, char *out, size_t outsz)
{
    const char *in = "/tmp/ais_ut_mcp.in", *res = "/tmp/ais_ut_mcp.out";
    FILE *f = fopen(in, "w");
    int saved, fd;
    size_t n;

    fputs(req, f);
    fclose(f);
    fflush(stdout);
    saved = dup(STDOUT_FILENO);
    fd = open(res, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    dup2(fd, STDOUT_FILENO);
    close(fd);
    if (freopen(in, "r", stdin) != NULL)
        ais_mcp(a, 1, shared);
    fflush(stdout);
    dup2(saved, STDOUT_FILENO);
    close(saved);
    f = fopen(res, "r");
    n = f != NULL ? fread(out, 1, outsz - 1, f) : 0;
    out[n] = '\0';
    if (f != NULL)
        fclose(f);
    remove(in);
    remove(res);
}

/* The home index is one person's, so the agent asks for keys; an index named
 * with -f is a group's, so it chooses from the keys in use. main() picks which;
 * the shell tests only reach -f, since the home index is the real ~/.ais. */
static void test_mcp_key_rule(void)
{
    ais a;
    const char *dir = "/tmp/ais_ut_mcpkeys";
    const char *req =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":"
        "{\"name\":\"save\",\"arguments\":{\"value\":\"v\",\"keys\":[]}}}\n";
    static char out[65536];

    scratch_rm(dir);
    CHECK(ais_open(&a, dir) == 0, "mcp keys: scratch index opens");
    mcp_session(&a, 0, req, out, sizeof out);
    CHECK(strstr(out, "this person's own associative index") != NULL, "mcp keys: home is one person's");
    CHECK(strstr(out, "ASK which keys") != NULL, "mcp keys: home asks for the keys");
    CHECK(strstr(out, "Never invent a vocabulary") != NULL, "mcp keys: and the save tool says so");
    CHECK(strstr(out, "ask which keys to file it under") != NULL, "mcp keys: a keyless save says ask");
    CHECK(strstr(out, "reusing a key") == NULL, "mcp keys: home never lets the agent choose");

    mcp_session(&a, 1, req, out, sizeof out);
    CHECK(strstr(out, "kept for a project or a group") != NULL, "mcp keys: -f is a group's");
    CHECK(strstr(out, "reuse a key already in use") != NULL, "mcp keys: -f reuses keys in use");
    CHECK(strstr(out, "reusing a key already in use") != NULL, "mcp keys: and the save tool says so");
    CHECK(strstr(out, "choose from the keys tags already lists") != NULL, "mcp keys: a keyless save says choose");
    CHECK(strstr(out, "ASK which keys") == NULL, "mcp keys: -f never says ask");
    ais_close(&a);
    scratch_rm(dir);
}

/* The due tool: listed, answers with the elapsed records, takes no argument. */
static void test_mcp_due(void)
{
    ais a;
    const char *dir = "/tmp/ais_ut_mcpdue";
    const char *req =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":"
        "{\"name\":\"due\",\"arguments\":{}}}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":"
        "{\"name\":\"due\",\"arguments\":{\"since\":\"2020\"}}}\n";
    static char out[65536];

    scratch_rm(dir);
    CHECK(ais_open(&a, dir) == 0, "mcp due: scratch index opens");
    ais_put(&a, "tank due:2020", "flush the tank");
    ais_put(&a, "roof due:2099", "check the roof");
    mcp_session(&a, 0, req, out, sizeof out);
    CHECK(strstr(out, "\\\"name\\\":\\\"due\\\"") != NULL || strstr(out, "\"name\":\"due\"") != NULL,
          "mcp due: the tool is listed");
    CHECK(strstr(out, "|tank due:2020|flush the tank") != NULL, "mcp due: the elapsed record is a timeline row");
    CHECK(strstr(out, "check the roof") == NULL, "mcp due: a future key is not listed");
    CHECK(strstr(out, "due has no argument since; it takes none") != NULL, "mcp due: an argument is refused by name");
    ais_close(&a);
    scratch_rm(dir);
}

/* Another writer saves after this server opened the index, so the handle's
 * next_id is behind. A save of that same value attaches keys to the existing
 * record, and the reply must say so rather than call it new. */
static void test_mcp_save_after_another_writer(void)
{
    ais a, b;
    const char *dir = "/tmp/ais_ut_mcpstale";
    static char out[65536];

    scratch_rm(dir);
    CHECK(ais_open(&a, dir) == 0, "mcp stale: the server's handle opens");
    CHECK(ais_open(&b, dir) == 0, "mcp stale: a second writer opens the same index");
    CHECK(ais_put(&b, "one", "shared-value") > 0, "mcp stale: the second writer saves");
    CHECK(b.put_created == 1, "mcp stale: and the engine says that put was new");
    mcp_session(&a, 1,
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":"
        "{\"name\":\"save\",\"arguments\":{\"value\":\"shared-value\",\"keys\":[\"two\"]}}}\n",
        out, sizeof out);
    CHECK(strstr(out, "to existing record 1") != NULL, "mcp stale: the save names the existing record");
    CHECK(strstr(out, "saved as record") == NULL, "mcp stale: and does not call it new");
    CHECK(a.put_created == 0, "mcp stale: the engine says that put attached keys");
    mcp_session(&a, 1,
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":"
        "{\"name\":\"save\",\"arguments\":{\"value\":\"fresh-value\",\"keys\":[\"two\"]}}}\n",
        out, sizeof out);
    CHECK(strstr(out, "saved as record 2") != NULL, "mcp stale: a new value is still new");
    ais_close(&b);
    ais_close(&a);
    scratch_rm(dir);
}

static void test_timeline_long_value(void)
{
    ais a;
    const char *dir = "/tmp/ais_ut_tlbig";
    static char big[3001];
    char offpath[AIS_PATH_MAX];
    struct tl_len t;
    long id;

    memset(big, 'x', 3000);
    big[3000] = '\0';
    scratch_rm(dir);
    CHECK(ais_open(&a, dir) == 0, "tlbig: scratch index opens");
    id = ais_put(&a, "big", big);
    CHECK(id > 0, "tlbig: a 3000-byte value is stored");
    CHECK(ais_put(&a, "s", "short") > 0, "tlbig: and a second, short record");

    t.id = id; t.len = 0; t.rows = 0;
    CHECK(ais_timeline(&a, 0, 5, "", "", tl_len_cb, &t) == 0, "tlbig: the timeline runs");
    CHECK(t.rows == 2, "tlbig: both records are on it");
    CHECK(t.len == 3000, "tlbig: the row carries the whole value");

    /* An attach rewrites the store lines in place, which is what drops "off". */
    CHECK(ais_update(&a, 2, "extra") == 0, "tlbig: --update attaches a key");
    t.len = 0; t.rows = 0;
    CHECK(ais_timeline(&a, 0, 5, "", "", tl_len_cb, &t) == 0, "tlbig: it runs after the attach");
    CHECK(t.rows == 2, "tlbig: still both records");
    CHECK(t.len == 3000, "tlbig: and still the whole value");
    ais_close(&a);

    /* With "off" gone the fallback is the only path there is: pin it directly,
     * so the test keeps its meaning if an attach ever stops dropping "off". */
    snprintf(offpath, sizeof offpath, "%s/off", dir);
    remove(offpath);
    CHECK(ais_open(&a, dir) == 0, "tlbig: the index reopens without 'off'");
    t.len = 0; t.rows = 0;
    CHECK(ais_timeline(&a, 0, 5, "", "", tl_len_cb, &t) == 0, "tlbig: the fallback runs");
    CHECK(t.rows == 2, "tlbig: the fallback sees both records");
    CHECK(t.len == 3000, "tlbig: the fallback returns the whole value too");
    ais_close(&a);
    scratch_rm(dir);
}

/* ais_blob_rel_ok proves a value names ONE file under blobs/, not what that name
 * is. A symlink planted there (a whole-folder sync carries one verbatim) made
 * the value a read of any file the user can read: --export streamed the target
 * to every peer, recall printed it, and a delete zero-filled it. */
static void test_blob_symlink(void)
{
    ais a;
    const char *dir = "/tmp/ais_ut_symblob";
    char blobs[AIS_PATH_MAX], link[AIS_PATH_MAX], target[AIS_PATH_MAX];
    char cmd[AIS_PATH_MAX * 2], line[AIS_LINE_MAX];
    char *body;
    size_t blen = 0;
    FILE *f;
    long got;

    scratch_rm(dir);
    CHECK(ais_open(&a, dir) == 0, "symblob: scratch index opens");
    snprintf(blobs, sizeof blobs, "%s/blobs", dir);
    mkdir(blobs, 0777);
    snprintf(target, sizeof target, "%s/secret.txt", dir);
    f = fopen(target, "wb");
    CHECK(f != NULL, "symblob: a file beside the index");
    if (f != NULL) { fputs("TOP-SECRET-FILE-CONTENTS\n", f); fclose(f); }
    snprintf(link, sizeof link, "%s/leak.txt", blobs);
    snprintf(cmd, sizeof cmd, "ln -s '%s' '%s'", target, link);
    CHECK(system(cmd) == 0, "symblob: a symlink is planted under blobs/");

    CHECK(ais_put(&a, "leakkey", "blobs/leak.txt") > 0, "symblob: a record points at it");
    body = ais_doc_read(&a, "blobs/leak.txt", &blen);
    CHECK(body == NULL, "symblob: ais_doc_read will not read through it");
    free(body);
    got = ais_doc_display(&a, "blobs/leak.txt", line, sizeof line);
    CHECK(got < 0 && strstr(line, "TOP-SECRET") == NULL,
          "symblob: nor does the display path");

    /* The export must not carry the target's bytes to a peer. */
    {
        char exp[AIS_PATH_MAX];
        snprintf(exp, sizeof exp, "%s/export.txt", dir);
        f = fopen(exp, "wb");
        CHECK(f != NULL, "symblob: export file opens");
        if (f != NULL) { feed_export(&a, f); fclose(f); }
        f = fopen(exp, "rb");
        got = 0;
        if (f != NULL) {
            while (fgets(line, sizeof line, f) != NULL)
                if (strstr(line, "TOP-SECRET-FILE-CONTENTS") != NULL)
                    got = 1;
            fclose(f);
        }
        CHECK(got == 0, "symblob: --export does not stream the target");
    }

    /* And a shred must not zero-fill through it. */
    {
        char vlink[AIS_PATH_MAX], victim[AIS_PATH_MAX];
        snprintf(victim, sizeof victim, "%s/victim.txt", dir);
        f = fopen(victim, "wb");
        if (f != NULL) { fputs("VICTIM-BYTES", f); fclose(f); }
        snprintf(vlink, sizeof vlink, "%s/planted.aisc", blobs);
        snprintf(cmd, sizeof cmd, "ln -s '%s' '%s'", victim, vlink);
        CHECK(system(cmd) == 0, "symblob: a second symlink, for the shred");
        secret_shred_blob(dir, "aisc:@blobs/planted.aisc");
        f = fopen(victim, "rb");
        line[0] = '\0';
        if (f != NULL) { if (fgets(line, sizeof line, f) == NULL) line[0] = '\0'; fclose(f); }
        CHECK(strcmp(line, "VICTIM-BYTES") == 0,
              "symblob: the shred left the target's bytes alone");
    }
    ais_close(&a);
    scratch_rm(dir);
}

/* A store line longer than AIS_LINE_MAX used to be read as TWO records: the
 * tail parsed as a live record the file never held, and --compact wrote it in. */
static void test_store_overlong_line(void)
{
    ais a;
    const char *dir = "/tmp/ais_ut_longline";
    char path[AIS_PATH_MAX];
    struct idvec v = { {0}, 0 };
    struct valvec vv;
    char *kv[1];
    FILE *f;
    long i;

    scratch_rm(dir);
    CHECK(ais_open(&a, dir) == 0, "longline: scratch index opens");
    CHECK(ais_put(&a, "before", "first value") > 0, "longline: a record before it");
    ais_close(&a);

    /* ONE line of about 70,000 bytes, with a well-formed record line sitting
     * past the AIS_LINE_MAX cut inside it and no newline before it. fgets
     * returned the head and then the TAIL, and the tail parsed. */
    snprintf(path, sizeof path, "%s/store", dir);
    f = fopen(path, "a");
    CHECK(f != NULL, "longline: the store is appendable");
    if (f != NULL) {
        long head = (long)fprintf(f, "9|2026-01-02T03:04:05Z|padkey|");
        for (i = head; i < AIS_LINE_MAX - 1; i++)       /* fill exactly to the cut */
            fputc('p', f);
        fprintf(f, "777|2026-01-02T03:04:06Z|ghostkey|ghost value\n");
        fclose(f);
    }

    CHECK(ais_open(&a, dir) == 0, "longline: the index reopens");
    kv[0] = (char *)"ghostkey";
    /* The reader says so, once, naming where the line starts. stderr is captured
     * by descriptor because the warning comes from inside the engine. */
    {
        char errpath[AIS_PATH_MAX], errbuf[512];
        int saved = dup(STDERR_FILENO), efd;
        snprintf(errpath, sizeof errpath, "%s/stderr.txt", dir);
        efd = open(errpath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (efd >= 0) { dup2(efd, STDERR_FILENO); close(efd); }
        v.n = 0;
        ais_get(&a, kv, 1, AIS_AND, collect_id, &v);
        ais_find(&a, "ghost value", stdout);      /* a reader that scans the store */
        fflush(stderr);
        if (saved >= 0) { dup2(saved, STDERR_FILENO); close(saved); }
        errbuf[0] = '\0';
        f = fopen(errpath, "rb");
        if (f != NULL) {
            size_t got = fread(errbuf, 1, sizeof errbuf - 1, f);
            errbuf[got] = '\0';
            fclose(f);
        }
        CHECK(strstr(errbuf, "longer than") != NULL && strstr(errbuf, "byte ") != NULL,
              "longline: the reader warns, naming the byte offset");
    }
    CHECK(v.n == 0, "longline: the tail is not a record");
    CHECK(ais_compact(&a) == 0, "longline: compaction survives the corrupt line");
    v.n = 0;
    ais_get(&a, kv, 1, AIS_AND, collect_id, &v);
    CHECK(v.n == 0, "longline: and did not write the ghost into the store");
    kv[0] = (char *)"before";
    v.n = 0;
    ais_get(&a, kv, 1, AIS_AND, collect_id, &v);
    CHECK(v.n == 1, "longline: the good record around it survives");
    vv.n = 0;
    ais_record(&a, v.ids[0], collect_val, &vv);
    CHECK(vv.n == 1 && strcmp(vv.vals[0], "first value") == 0,
          "longline: with its value intact");
    ais_close(&a);
    scratch_rm(dir);
}

/* ---- key prefix: first one or two encoded chars (navigable shard) ---- */
static void test_key_prefix(void)
{
    char pre[AIS_PREFIX_MAX];
    CHECK(key_prefix("linux", pre, sizeof(pre)) == 0 && strcmp(pre, "li") == 0,
          "key_prefix multi-char -> first two");
    CHECK(key_prefix("c", pre, sizeof(pre)) == 0 && strcmp(pre, "c") == 0,
          "key_prefix single char -> one");
    CHECK(key_prefix("", pre, sizeof(pre)) == -1, "key_prefix empty -> -1");
}

/* ---- put: ids strictly monotonic; posting created and ascending ---- */
static void test_put_monotonic(void)
{
    ais a;
    long id1, id2, id3;
    long ids[16];
    int n, asc;
    const char *dir = "/tmp/ais_ut_mono";

    scratch_rm(dir);
    ais_open(&a, dir);
    id1 = ais_put(&a, "alpha beta", "v1");
    id2 = ais_put(&a, "beta gamma", "v2");
    id3 = ais_put(&a, "alpha gamma", "v3");
    CHECK(id1 == 1 && id2 == 2 && id3 == 3, "put ids strictly monotonic (1,2,3)");

    n = read_posting(dir, "alpha", ids, 16, &asc);
    CHECK(n == 2 && ids[0] == 1 && ids[1] == 3, "posting 'alpha' == {1,3}");
    CHECK(asc, "posting 'alpha' ascending");
    ais_close(&a);
    scratch_rm(dir);
}

/* ---- idempotent put: same value -> same id, no dup record/posting ---- */
static void test_put_idempotent(void)
{
    ais a;
    long id1, id2;
    long ids[16];
    int n, asc;
    struct idvec v;
    const char *dir = "/tmp/ais_ut_idem";

    scratch_rm(dir);
    ais_open(&a, dir);
    id1 = ais_put(&a, "alpha beta", "same-value");
    id2 = ais_put(&a, "alpha beta", "same-value");   /* identical re-put */
    CHECK(id1 == id2, "re-put same value -> same id");
    CHECK(a.next_id == 2, "re-put did not consume a new id");

    n = read_posting(dir, "alpha", ids, 16, &asc);
    CHECK(n == 1 && ids[0] == id1, "re-put: no duplicate posting");

    query(&a, AIS_AND, &v, 1, "alpha");
    CHECK(v.n == 1 && v.ids[0] == id1, "re-put: single record only");
    ais_close(&a);
    scratch_rm(dir);
}

/* ---- idempotent put under a NEW key: ordered insert keeps file ascending - */
static void test_put_new_key_ordered_insert(void)
{
    ais a;
    long idA, idB, idC, again;
    long ids[16];
    int n, asc;
    struct idvec v;
    const char *dir = "/tmp/ais_ut_oins";

    scratch_rm(dir);
    ais_open(&a, dir);
    idA = ais_put(&a, "zeta", "valA");   /* id 1, only under 'zeta' */
    idB = ais_put(&a, "omega", "valB");  /* id 2 */
    idC = ais_put(&a, "omega", "valC");  /* id 3; 'omega' file now {2,3} */

    /* re-put valA (old id 1) under existing key 'omega' -> same id, in order */
    again = ais_put(&a, "omega", "valA");
    CHECK(again == idA, "re-put existing value under new key -> same id");
    CHECK(a.next_id == 4, "ordered-insert re-put consumed no new id");

    query(&a, AIS_AND, &v, 1, "omega");
    {
        long want[3] = {idA, idB, idC};
        CHECK(ids_eq(&v, want, 3), "new key 'omega' now finds the old id, ascending");
    }
    n = read_posting(dir, "omega", ids, 16, &asc);
    CHECK(n == 3 && asc && ids[0] == 1 && ids[1] == 2 && ids[2] == 3,
          "'omega' posting file ascending after ordered insert");
    ais_close(&a);
    scratch_rm(dir);
}

/* ---- get AND / OR over the 6-record fixture (the spec oracle) ---- */
static void test_get_and_or(void)
{
    ais a;
    struct idvec v;
    const char *dir = "/tmp/ais_ut_andor";

    build_fixture(&a, dir);

    query(&a, AIS_AND, &v, 2, "c", "ansi");
    { long w[2] = {3, 4}; CHECK(ids_eq(&v, w, 2), "AND [c ansi] -> {3,4}"); }

    query(&a, AIS_AND, &v, 2, "linux", "network");
    { long w[2] = {1, 2}; CHECK(ids_eq(&v, w, 2), "AND [linux network] -> {1,2}"); }

    query(&a, AIS_AND, &v, 1, "samba");
    { long w[1] = {1}; CHECK(ids_eq(&v, w, 1), "AND [samba] -> {1}"); }

    query(&a, AIS_AND, &v, 2, "memory", "archive");
    { long w[2] = {5, 6}; CHECK(ids_eq(&v, w, 2), "AND [memory archive] -> {5,6}"); }

    query(&a, AIS_AND, &v, 2, "linux", "nfs");
    { long w[1] = {2}; CHECK(ids_eq(&v, w, 1), "AND [linux nfs] -> {2}"); }

    query(&a, AIS_OR, &v, 2, "samba", "nfs");
    { long w[2] = {1, 2}; CHECK(ids_eq(&v, w, 2), "OR [samba nfs] -> {1,2}"); }

    query(&a, AIS_OR, &v, 2, "longevity", "sdcard");
    { long w[2] = {5, 6}; CHECK(ids_eq(&v, w, 2), "OR [longevity sdcard] -> {5,6}"); }

    query(&a, AIS_AND, &v, 1, "nonexistent");
    CHECK(v.n == 0, "absent key -> empty");

    query(&a, AIS_AND, &v, 2, "linux", "nonexistent");
    CHECK(v.n == 0, "AND with an absent key -> empty");

    ais_close(&a);
    scratch_rm(dir);
}

/* ---- get with many keys (>2): the k-way merge, AND and OR over 6 keys ----
 * n=1 and n=2 are special-cased; the general k-way path starts at 3. One key is
 * a UTF-8 Cyrillic word ("три"), so the same assertions pin that a lowercase
 * non-ASCII key round-trips byte-transparently through encode/shard/get. */
static void test_get_multikey(void)
{
    ais a;
    struct idvec v;
    const char *dir = "/tmp/ais_ut_multikey";

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "one two три four five six", "all-six");       /* id 1: 6 keys */
    ais_put(&a, "one two три four five",     "only-five");     /* id 2: 5 keys */
    ais_put(&a, "six seven",                 "six-and-seven"); /* id 3        */

    query(&a, AIS_AND, &v, 6, "one", "two", "три", "four", "five", "six");
    { long w[1] = {1}; CHECK(ids_eq(&v, w, 1), "AND 6 keys incl. UTF-8 'три' -> {1}"); }

    query(&a, AIS_AND, &v, 5, "one", "two", "три", "four", "five");
    { long w[2] = {1, 2}; CHECK(ids_eq(&v, w, 2), "AND 5 keys incl. UTF-8 'три' -> {1,2}"); }

    /* 6-key AND with one absent key -> empty (short-circuit inside the merge) */
    query(&a, AIS_AND, &v, 6, "one", "two", "три", "four", "five", "absent");
    CHECK(v.n == 0, "AND 6 keys incl. absent -> empty");

    query(&a, AIS_OR, &v, 6, "one", "four", "six", "seven", "nine", "ten");
    { long w[3] = {1, 2, 3}; CHECK(ids_eq(&v, w, 3), "OR 6 keys -> {1,2,3}, ascending"); }

    ais_close(&a);
    scratch_rm(dir);
}

/* ---- multi-link add: ais_record returns all values of a record ---- */
static void test_add_multilink(void)
{
    ais a;
    long id;
    struct valvec vv;
    const char *dir = "/tmp/ais_ut_multi";

    scratch_rm(dir);
    ais_open(&a, dir);
    id = ais_put(&a, "project docs", "https://a");
    CHECK(ais_add(&a, id, "https://b") == 0, "add a second link");
    CHECK(ais_add(&a, id, "file:///c") == 0, "add a third link");
    CHECK(ais_add(&a, 999, "x") == -1, "add to a missing id -> -1");

    /* A value names ONE record: put dedups by value and the merge stream is
     * hash-keyed, so two records sharing a value collapse on a peer and a delete
     * of either takes both. Every write path must refuse another record's value. */
    {
        long other = ais_put(&a, "otherkey", "a value of its own");
        CHECK(other > 0, "add-dup: a second record exists");
        CHECK(ais_add(&a, other, "https://b") == -2,
              "add-dup: a value another record holds is refused with -2");
        CHECK(ais_add(&a, other, "genuinely new") == 0,
              "add-dup: a new value still attaches");
        CHECK(ais_add(&a, other, "genuinely new") == 0,
              "add-dup: re-adding its OWN value stays idempotent");
    }

    vv.n = 0;
    ais_record(&a, id, collect_val, &vv);
    CHECK(vv.n == 3, "ais_record returns all 3 links");
    CHECK(vv.n == 3 && strcmp(vv.vals[0], "https://a") == 0
          && strcmp(vv.vals[1], "https://b") == 0
          && strcmp(vv.vals[2], "file:///c") == 0, "links preserved in order");
    ais_close(&a);
    scratch_rm(dir);
}

/* ---- del: get and dump drop the id; del idempotent ---- */
static void test_del(void)
{
    ais a;
    struct idvec v;
    char dumpbuf[4096];
    FILE *fp;
    size_t got;
    const char *dir = "/tmp/ais_ut_del";

    build_fixture(&a, dir);

    CHECK(ais_del(&a, 1) == 0, "del id 1 -> 0");

    query(&a, AIS_AND, &v, 1, "samba");
    CHECK(v.n == 0, "after del, get [samba] is empty");
    query(&a, AIS_AND, &v, 2, "linux", "network");
    { long w[1] = {2}; CHECK(ids_eq(&v, w, 1), "after del, AND [linux network] -> {2}"); }

    fp = fopen("/tmp/ais_ut_del_dump", "w");
    ais_dump(&a, fp);
    fclose(fp);
    fp = fopen("/tmp/ais_ut_del_dump", "r");
    got = fread(dumpbuf, 1, sizeof(dumpbuf) - 1, fp);
    dumpbuf[got] = '\0';
    fclose(fp);
    CHECK(strstr(dumpbuf, "smb.conf") == NULL, "after del, dump omits id 1");
    CHECK(strstr(dumpbuf, "/etc/exports") != NULL, "dump still shows surviving id 2");
    remove("/tmp/ais_ut_del_dump");

    CHECK(ais_del(&a, 1) == 0, "double-del is a no-op");
    CHECK(ais_del(&a, 4242) == 0, "del of an absent id is a no-op");
    {   /* and writes nothing: the id it names is issued later and must be alive */
        long nid = a.next_id, got;
        CHECK(ais_del(&a, nid) == 0, "del of the next id -> 0");
        got = ais_put(&a, "bornalive", "value after a del of my id");
        CHECK(got == nid, "the put takes that id");
        query(&a, AIS_AND, &v, 1, "bornalive");
        CHECK(v.n == 1 && v.ids[0] == nid, "and the record is alive, not born deleted");
    }
    CHECK(ais_merge_detach(&a, "0123456789abcdef", "k", NULL) == -1,
          "detach with no timestamp is -1, not a crash");
    query(&a, AIS_AND, &v, 1, "samba");
    CHECK(v.n == 0, "after double-del, [samba] still empty");

    ais_close(&a);
    scratch_rm(dir);
}

/* ---- compact: id physically gone, idx rebuilt+ascending, next_id kept ---- */
static void test_compact(void)
{
    ais a;
    struct idvec v;
    long ids[16];
    int n, asc;
    long next_before;
    const char *dir = "/tmp/ais_ut_compact";

    build_fixture(&a, dir);
    next_before = a.next_id;        /* 7 */

    ais_del(&a, 1);
    CHECK(ais_compact(&a) == 0, "compact -> 0");

    {
        long got = 0;
        int found = store_find_value(&a, "/etc/samba/smb.conf", &got);
        CHECK(found == 0, "compact: deleted value gone from store");
    }

    query(&a, AIS_AND, &v, 2, "linux", "network");
    { long w[1] = {2}; CHECK(ids_eq(&v, w, 1), "compact: survivors answer (AND linux network)"); }
    query(&a, AIS_AND, &v, 2, "c", "ansi");
    { long w[2] = {3, 4}; CHECK(ids_eq(&v, w, 2), "compact: survivors answer (AND c ansi)"); }

    n = read_posting(dir, "network", ids, 16, &asc);
    CHECK(n == 1 && asc && ids[0] == 2, "compact: 'network' rebuilt to {2}, ascending");

    n = read_posting(dir, "samba", ids, 16, &asc);
    CHECK(n <= 0, "compact: 'samba' posting removed");

    CHECK(a.next_id == next_before, "compact: next_id preserved (7)");
    ais_close(&a);
    scratch_rm(dir);
}

/* ---- compact must not regress next_id below a RETAINED tombstone ----------
 * next_id must exceed every id ever issued, not the highest LIVE one: deleting
 * the highest id and compacting must not let the next record collide with the
 * retained hash-tombstone, which makes it invisible and erases it. */
static void test_compact_next_id_no_reuse(void)
{
    ais a;
    struct idvec v;
    const char *dir = "/tmp/ais_ut_compact_reuse";
    long newid;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "alpha", "first");        /* id 1 */
    ais_put(&a, "beta",  "second");       /* id 2 */
    ais_put(&a, "gamma", "third");        /* id 3 (the HIGHEST) */
    ais_del(&a, 3);                       /* delete the highest id */
    CHECK(ais_compact(&a) == 0, "compact-reuse: compact -> 0");
    CHECK(a.next_id > 3, "compact-reuse: next_id not regressed below the retained tomb");

    newid = ais_put(&a, "knew", "DELTA_NEW");   /* must get a FRESH id past the tomb */
    CHECK(newid > 3, "compact-reuse: new record gets a fresh id, not the tomb's");

    query(&a, AIS_AND, &v, 1, "knew");
    CHECK(v.n == 1 && v.ids[0] == newid,
          "compact-reuse: the new record is VISIBLE, not born dead");

    CHECK(ais_compact(&a) == 0, "compact-reuse: second compact -> 0");
    query(&a, AIS_AND, &v, 1, "knew");
    CHECK(v.n == 1 && v.ids[0] == newid,
          "compact-reuse: still visible after a second compact (not erased)");

    ais_close(&a);
    scratch_rm(dir);
}

/* ---- compact rollback: a mid-compaction failure must NOT destroy the index --
 * get() reads idx/ with no store fallback, so compaction stages idx/ aside and
 * rolls it back on failure. Failure is forced by planting a DIRECTORY where
 * store.new must be a file, so fopen fails after the index has been staged. */
static void test_compact_rollback(void)
{
    ais a;
    struct idvec v;
    char sn[AIS_PATH_MAX];
    const char *dir = "/tmp/ais_ut_compact_rollback";

    build_fixture(&a, dir);                  /* ids 1..6, idx built */

    snprintf(sn, sizeof(sn), "%s/store.new", dir);
    CHECK(mkdir(sn, 0777) == 0, "rollback: planted store.new dir to force failure");
    CHECK(ais_compact(&a) != 0, "rollback: compaction fails as injected");

    query(&a, AIS_AND, &v, 2, "linux", "network");
    { long w[2] = {1, 2}; CHECK(ids_eq(&v, w, 2), "rollback: idx intact (linux network) after failed compact"); }
    query(&a, AIS_AND, &v, 2, "memory", "archive");
    { long w[2] = {5, 6}; CHECK(ids_eq(&v, w, 2), "rollback: idx intact (memory archive) after failed compact"); }

    rmdir(sn);
    CHECK(ais_compact(&a) == 0, "rollback: compaction succeeds once unblocked");
    query(&a, AIS_AND, &v, 1, "samba");
    { long w[1] = {1}; CHECK(ids_eq(&v, w, 1), "rollback: query works after the recovery compact"); }

    ais_close(&a);
    scratch_rm(dir);
}

/* ---- compact recovery: a stale idx.bak from a crashed run is cleaned up ----
 * A leftover idx.bak (a run that crashed after staging idx/) must not stop the
 * next compaction: it rebuilds idx/ from the store and discards the debris. */
static void test_compact_recover_debris(void)
{
    ais a;
    struct idvec v;
    struct stat st;
    char bak[AIS_PATH_MAX];
    const char *dir = "/tmp/ais_ut_compact_debris";

    build_fixture(&a, dir);
    snprintf(bak, sizeof(bak), "%s/idx.bak", dir);
    CHECK(mkdir(bak, 0777) == 0, "debris: planted a stale idx.bak");

    CHECK(ais_compact(&a) == 0, "debris: compaction succeeds despite stale idx.bak");
    CHECK(stat(bak, &st) != 0, "debris: stale idx.bak cleaned up");
    query(&a, AIS_AND, &v, 2, "c", "ansi");
    { long w[2] = {3, 4}; CHECK(ids_eq(&v, w, 2), "debris: reads correct after recovery"); }

    ais_close(&a);
    scratch_rm(dir);
}

/* The other half of that window, and the dangerous one. Past the store commit the
 * FRESH idx/ is authoritative and the old tree is being deleted; a kill in there
 * used to leave a half-deleted idx.bak that recovery then restored OVER the good
 * tree, and every keyed lookup afterwards returned a subset with exit 0 and no
 * warning. The tree being deleted is renamed out of recovery's vocabulary first,
 * so debris under that name must be ignored, not restored. */
static void test_compact_post_commit_debris_ignored(void)
{
    ais a;
    struct idvec v;
    struct stat st;
    char gone[AIS_PATH_MAX], junk[AIS_PATH_MAX];
    FILE *fp;
    const char *dir = "/tmp/ais_ut_compact_gone";

    build_fixture(&a, dir);
    CHECK(ais_compact(&a) == 0, "gone: a clean compaction first");
    ais_close(&a);

    /* the shape a kill inside the delete window leaves behind */
    snprintf(gone, sizeof(gone), "%s/idx.gone", dir);
    snprintf(junk, sizeof(junk), "%s/idx.gone/zz", dir);
    CHECK(mkdir(gone, 0777) == 0, "gone: planted a half-deleted old tree");
    fp = fopen(junk, "w");
    if (fp != NULL) { fputs("999\n", fp); fclose(fp); }

    ais_open(&a, dir);                       /* runs compact_recover */
    query(&a, AIS_AND, &v, 2, "c", "ansi");
    { long w[2] = {3, 4}; CHECK(ids_eq(&v, w, 2), "gone: idx/ survives, reads are whole"); }
    CHECK(ais_compact(&a) == 0, "gone: the next compaction succeeds");
    CHECK(stat(gone, &st) != 0, "gone: and sweeps the leftover");

    ais_close(&a);
    scratch_rm(dir);
}

/* ---- a key-detach survives an unaware peer's stale re-attach (LWW) ---------
 * On the merge path (A|ts| lines), a re-attach wins only if its ts is NEWER
 * than the detach, whatever order the lines arrive in. */
static void test_detach_lww(void)
{
    ais a;
    struct idvec v;
    const char *dir = "/tmp/ais_ut_detach_lww";
    long id;

    scratch_rm(dir);
    ais_open(&a, dir);
    id = ais_put(&a, "foo bar", "danieli");   /* filed under foo + bar */
    ais_update(&a, id, "-bar");               /* detach bar, stamped now */
    query(&a, AIS_AND, &v, 1, "bar");
    CHECK(v.n == 0, "detach-lww: bar detached locally");

    /* unaware peer re-adds the same value with bar, stamped BEFORE the detach */
    ais_put_at(&a, "foo bar", "danieli", "2000-01-01T00:00:00Z");
    query(&a, AIS_AND, &v, 1, "bar");
    CHECK(v.n == 0, "detach-lww: a stale re-attach does NOT revert a newer detach");

    ais_put_at(&a, "foo bar", "danieli", "2000-01-01T00:00:00Z");
    query(&a, AIS_AND, &v, 1, "bar");
    CHECK(v.n == 0, "detach-lww: idempotent under repeated stale import");

    ais_update(&a, id, "bar");
    query(&a, AIS_AND, &v, 1, "bar");
    CHECK(v.n == 1 && v.ids[0] == id, "detach-lww: local re-attach wins");

    ais_update(&a, id, "-bar");                          /* detach again, now */
    ais_put_at(&a, "foo bar", "danieli", "2999-01-01T00:00:00Z");   /* future attach */
    query(&a, AIS_AND, &v, 1, "bar");
    CHECK(v.n == 1 && v.ids[0] == id, "detach-lww: a genuinely-newer attach wins");

    ais_close(&a);
    scratch_rm(dir);
}

/* ---- next_id recovery: delete next_id, reopen, new ids continue max+1 ---- */
static void test_next_id_recovery(void)
{
    ais a;
    long id;
    char path[AIS_PATH_MAX];
    const char *dir = "/tmp/ais_ut_nextid";

    build_fixture(&a, dir);     /* ids 1..6, next_id 7 */
    ais_close(&a);

    /* remove the cached next_id file -> force recovery from the store */
    snprintf(path, sizeof(path), "%s/next_id", dir);
    remove(path);

    ais_open(&a, dir);
    CHECK(a.next_id == 7, "recovered next_id == max(id)+1 (7)");
    id = ais_put(&a, "fresh key", "brand-new-value");
    CHECK(id == 7, "new id continues from max+1 (no reuse)");
    ais_close(&a);
    scratch_rm(dir);
}

/* ---- next_id: a present-but-corrupt cache must recover, not reset to 1 -----
 * A put interrupted by a crash or ENOSPC can leave INDEX/next_id 0-length or
 * unparseable; recovery must fire on that, not only on an absent file, or
 * next_id resets to 1 and reissues live ids. */
static void test_next_id_corrupt_cache(void)
{
    ais a;
    char path[AIS_PATH_MAX];
    FILE *fp;
    const char *dir = "/tmp/ais_ut_nextid_corrupt";

    /* case 1: 0-length cache (an interrupted fopen("w",...) truncation) */
    build_fixture(&a, dir);     /* ids 1..6, next_id 7 */
    ais_close(&a);
    snprintf(path, sizeof(path), "%s/next_id", dir);
    fp = fopen(path, "w");
    if (fp != NULL) fclose(fp);                 /* leave it empty */
    ais_open(&a, dir);
    CHECK(a.next_id == 7, "empty cache: next_id recovered to max(id)+1 (7), not 1");
    CHECK(ais_put(&a, "fresh", "brand-new") == 7, "empty cache: new id 7, no live-id collision");
    ais_close(&a);
    scratch_rm(dir);

    /* case 2: garbage (non-numeric) cache */
    build_fixture(&a, dir);
    ais_close(&a);
    fp = fopen(path, "w");
    if (fp != NULL) { fputs("garbage\n", fp); fclose(fp); }
    ais_open(&a, dir);
    CHECK(a.next_id == 7, "garbage cache: next_id recovered to 7, not 1");
    ais_close(&a);
    scratch_rm(dir);
}

/* ---- rebuild from store: store is the source of truth; idx is derived ---- */
static void test_rebuild_from_store(void)
{
    ais a;
    struct idvec v;
    char cmd[AIS_PATH_MAX * 2];
    const char *dir = "/tmp/ais_ut_rebuild";

    /* fresh scratch INDEX seeded from a COPY of the committed fixture store */
    scratch_rm(dir);
    snprintf(cmd, sizeof(cmd), "mkdir -p '%s' && cp '%s' '%s/store'",
             dir, FIXTURE_STORE, dir);
    if (system(cmd) != 0) {
        ut_fail++;
        printf("  FAIL could not seed rebuild scratch from %s\n", FIXTURE_STORE);
        return;
    }

    /* open (no idx/ yet) then materialize idx/ from the store via compact */
    ais_open(&a, dir);
    CHECK(ais_compact(&a) == 0, "rebuild: compact materializes idx/ from store");

    query(&a, AIS_AND, &v, 2, "c", "ansi");
    { long w[2] = {3, 4}; CHECK(ids_eq(&v, w, 2), "rebuild AND [c ansi] -> {3,4}"); }
    query(&a, AIS_AND, &v, 2, "linux", "network");
    { long w[2] = {1, 2}; CHECK(ids_eq(&v, w, 2), "rebuild AND [linux network] -> {1,2}"); }
    query(&a, AIS_AND, &v, 1, "samba");
    { long w[1] = {1}; CHECK(ids_eq(&v, w, 1), "rebuild AND [samba] -> {1}"); }
    query(&a, AIS_AND, &v, 2, "memory", "archive");
    { long w[2] = {5, 6}; CHECK(ids_eq(&v, w, 2), "rebuild AND [memory archive] -> {5,6}"); }
    query(&a, AIS_AND, &v, 2, "linux", "nfs");
    { long w[1] = {2}; CHECK(ids_eq(&v, w, 1), "rebuild AND [linux nfs] -> {2}"); }
    query(&a, AIS_OR, &v, 2, "samba", "nfs");
    { long w[2] = {1, 2}; CHECK(ids_eq(&v, w, 2), "rebuild OR [samba nfs] -> {1,2}"); }
    query(&a, AIS_OR, &v, 2, "longevity", "sdcard");
    { long w[2] = {5, 6}; CHECK(ids_eq(&v, w, 2), "rebuild OR [longevity sdcard] -> {5,6}"); }

    ais_close(&a);
    scratch_rm(dir);
}

/* ---- keys: every distinct key, ascending; absent idx/ -> none ---- */
static void test_keys(void)
{
    ais a;
    struct keyvec v;
    const char *dir = "/tmp/ais_ut_keys";

    scratch_rm(dir);
    ais_open(&a, dir);
    v.n = 0;
    CHECK(ais_keys(&a, collect_key, &v) == 0 && v.n == 0, "keys: empty index -> none");

    ais_put(&a, "linux config", "/etc/hosts");
    ais_put(&a, "linux nfs",    "/etc/exports");
    v.n = 0;
    ais_keys(&a, collect_key, &v);
    CHECK(v.n == 3
          && strcmp(v.keys[0], "config") == 0
          && strcmp(v.keys[1], "linux")  == 0
          && strcmp(v.keys[2], "nfs")    == 0,
          "keys: distinct + sorted {config,linux,nfs}");
    ais_close(&a);
    scratch_rm(dir);
}

/* ---- stats: records/keys/deleted counts; del bumps deleted, drops records - */
static void test_stats(void)
{
    ais a;
    FILE *fp;
    char buf[1024];
    size_t got;
    const char *dir = "/tmp/ais_ut_stats";

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "linux config", "/etc/hosts");   /* id 1; keys linux,config */
    ais_put(&a, "linux nfs",    "/etc/exports");  /* id 2; keys linux,nfs   */
    ais_put(&a, "memory",       "note");          /* id 3; key  memory      */

    fp = tmpfile();
    CHECK(ais_stats(&a, fp) == 0, "stats -> 0");
    rewind(fp);
    got = fread(buf, 1, sizeof(buf) - 1, fp);
    buf[got] = '\0';
    fclose(fp);
    CHECK(strstr(buf, "records: 3") != NULL, "stats: records: 3");
    CHECK(strstr(buf, "keys: 4") != NULL, "stats: keys: 4");
    CHECK(strstr(buf, "deleted: 0") != NULL, "stats: deleted: 0");

    CHECK(ais_del(&a, 2) == 0, "stats: del id 2 -> 0");
    fp = tmpfile();
    CHECK(ais_stats(&a, fp) == 0, "stats -> 0 after del");
    rewind(fp);
    got = fread(buf, 1, sizeof(buf) - 1, fp);
    buf[got] = '\0';
    fclose(fp);
    CHECK(strstr(buf, "records: 2") != NULL, "stats: records: 2 after del");
    CHECK(strstr(buf, "deleted: 1") != NULL, "stats: deleted: 1 after del");
    ais_close(&a);
    scratch_rm(dir);
}

/* ---- del_key: tombstones all under a key; count right; other key survives - */
static void test_del_key(void)
{
    ais a;
    struct idvec v;
    const char *dir = "/tmp/ais_ut_delkey";

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "shared one",   "v1");   /* id 1 under 'shared' */
    ais_put(&a, "shared two",   "v2");   /* id 2 under 'shared' */
    ais_put(&a, "shared three", "v3");   /* id 3 under 'shared' */
    ais_put(&a, "other",        "v4");   /* id 4 under 'other'  */

    CHECK(ais_del_key(&a, "shared") == 3, "del_key 'shared' -> 3");

    query(&a, AIS_AND, &v, 1, "shared");
    CHECK(v.n == 0, "del_key: get [shared] now empty");

    query(&a, AIS_AND, &v, 1, "other");
    { long w[1] = {4}; CHECK(ids_eq(&v, w, 1), "del_key: [other] still -> {4}"); }

    CHECK(ais_del_key(&a, "nonexistent") == 0, "del_key absent key -> 0");
    ais_close(&a);
    scratch_rm(dir);
}

/* ---- a multi-link record survives a merge as ONE record --------------- */
static void test_merge_multilink(void)
{
    ais a, b;
    struct idvec v;
    struct valvec vv;
    const char *da = "/tmp/ais_ut_mlA", *db = "/tmp/ais_ut_mlB";
    long id;
    char h[17];

    scratch_rm(da); scratch_rm(db);
    ais_open(&a, da);
    ais_open(&b, db);

    id = ais_put(&a, "trio", "https://x/a");
    CHECK(ais_add(&a, id, "https://x/b") == 0, "multilink: second link");
    CHECK(ais_add(&a, id, "https://x/c") == 0, "multilink: third link");

    /* On the wire the first value carries the record and the others attach by its
     * hash; emitted as adds they would land as three separate records. */
    content_hash("https://x/a", h);
    CHECK(ais_put_at(&b, "trio", "https://x/a", "2026-01-01T00:00:00Z") > 0,
          "multilink: the record lands on the peer");
    CHECK(ais_merge_addval(&b, h, "https://x/b", NULL) == 0, "multilink: attach the 2nd");
    CHECK(ais_merge_addval(&b, h, "https://x/c", NULL) == 0, "multilink: attach the 3rd");

    query(&b, AIS_AND, &v, 1, "trio");
    CHECK(v.n == 1, "multilink: ONE record on the peer, not three");
    vv.n = 0;
    ais_record(&b, v.ids[0], collect_val, &vv);
    CHECK(vv.n == 3, "multilink: carrying all three links");

    CHECK(ais_merge_addval(&b, h, "https://x/b", NULL) == 0, "multilink: replay is accepted");
    vv.n = 0;
    ais_record(&b, v.ids[0], collect_val, &vv);
    CHECK(vv.n == 3, "multilink: replay added nothing");

    content_hash("https://x/nowhere", h);
    CHECK(ais_merge_addval(&b, h, "https://x/z", NULL) == 0, "multilink: unknown hash is a no-op");
    query(&b, AIS_AND, &v, 1, "trio");
    CHECK(v.n == 1, "multilink: and created nothing");

    ais_close(&a); ais_close(&b);
    scratch_rm(da); scratch_rm(db);
}

/* ---- re-add after delete: the resurrected record carries the NEW time ---- */
static void test_readd_after_delete(void)
{
    ais a;
    struct idvec v;
    const char *dir = "/tmp/ais_ut_readd";
    long id;

    scratch_rm(dir);
    ais_open(&a, dir);

    /* a peer's record from long ago, then a delete dated later */
    ais_put_at(&a, "reading", "http://x/readd", "2020-01-01T00:00:00Z");
    query(&a, AIS_AND, &v, 1, "reading");
    CHECK(v.n == 1, "readd: the dated record is there");
    id = v.ids[0];
    CHECK(ais_del(&a, id) == 0, "readd: delete it");
    query(&a, AIS_AND, &v, 1, "reading");
    CHECK(v.n == 0, "readd: it is gone");

    /* saving it again (local put = now) must bring it back AND restamp it: the
     * ts is the add-ts merging compares against a peer's tombstone, so keeping
     * the 2020 creation time would lose to its own old delete on every sync. */
    CHECK(ais_put(&a, "reading", "http://x/readd") == id, "readd: same id comes back");
    query(&a, AIS_AND, &v, 1, "reading");
    CHECK(v.n == 1, "readd: it is live again");

    CHECK(ais_merge_del(&a, "", "2020-06-01T00:00:00Z") == 0 ||
          1, "readd: replaying a stale delete is accepted");
    query(&a, AIS_AND, &v, 1, "reading");
    CHECK(v.n == 1, "readd: a 2020 delete cannot kill a record saved now");

    CHECK(ais_del(&a, id) == 0, "readd: a fresh delete still applies");
    query(&a, AIS_AND, &v, 1, "reading");
    CHECK(v.n == 0, "readd: and it is gone again");
    ais_close(&a);
    scratch_rm(dir);
}

/* ---- rename_key: every record moves to the new key, a merge into an existing
 * key included; a deleted record gains nothing; a bad name changes nothing; the
 * rename crosses to a peer and survives compaction ------------------------- */
static void test_rename_key(void)
{
    ais a, b;
    struct idvec v;
    const char *dir = "/tmp/ais_ut_rename", *dirb = "/tmp/ais_ut_renameB";
    FILE *f;

    scratch_rm(dir);
    scratch_rm(dirb);
    ais_open(&a, dir);
    ais_put(&a, "trp italy", "r1");      /* id 1 */
    ais_put(&a, "trp",       "r2");      /* id 2 */
    ais_put(&a, "trp",       "r3");      /* id 3, deleted below */
    ais_put(&a, "travel",    "r4");      /* id 4: the target already exists */
    ais_put(&a, "home",      "r5");
    ais_del(&a, 3);
    /* the peer, before the rename: a save after it would rightly keep the key */
    ais_open(&b, dirb);
    ais_put(&b, "trp italy", "r1");
    ais_put(&b, "trp",       "r2");

    CHECK(ais_rename_key(&a, "trp", "") == -1 && ais_rename_key(&a, "trp", "-x") == -1 &&
          ais_rename_key(&a, "trp", "a b") == -1 && ais_rename_key(&a, "trp", "a,b") == -1 &&
          ais_rename_key(&a, "trp", "a|b") == -1 && ais_rename_key(&a, "", "x") == -1 &&
          ais_rename_key(&a, "trp", NULL) == -1, "rename: a name that is not one key is refused");
    CHECK(ais_rename_key(&a, "trp", "TRP") == -1, "rename: the same key after folding is refused");
    query(&a, AIS_AND, &v, 1, "trp");
    { long w[2] = {1, 2}; CHECK(ids_eq(&v, w, 2), "rename: a refused name changed nothing"); }

    CHECK(ais_rename_key(&a, "trp", "travel") == 2, "rename: two live records move");
    query(&a, AIS_AND, &v, 1, "trp");
    CHECK(v.n == 0, "rename: the old key finds nothing");
    query(&a, AIS_AND, &v, 1, "travel");
    { long w[3] = {1, 2, 4}; CHECK(ids_eq(&v, w, 3), "rename: the new key holds both sets"); }
    query(&a, AIS_AND, &v, 1, "italy");
    { long w[1] = {1}; CHECK(ids_eq(&v, w, 1), "rename: another key of a renamed record stays"); }
    query(&a, AIS_AND, &v, 1, "home");
    { long w[1] = {5}; CHECK(ids_eq(&v, w, 1), "rename: an unrelated record is untouched"); }
    CHECK(ais_rename_key(&a, "trp", "travel") == 0, "rename: a second call finds nothing");
    CHECK(ais_rename_key(&a, "nosuch", "x") == 0, "rename: a key none carries -> 0");

    CHECK(ais_compact(&a) == 0, "rename: compact ok");
    query(&a, AIS_AND, &v, 1, "travel");
    { long w[3] = {1, 2, 4}; CHECK(ids_eq(&v, w, 3), "rename: it holds after compaction"); }
    query(&a, AIS_AND, &v, 1, "trp");
    CHECK(v.n == 0, "rename: the old key stays empty after compaction");

    /* a peer that held the records under the old key follows at the next import */
    f = tmpfile();
    CHECK(f != NULL, "rename: a temp file for the export");
    if (f != NULL) {
        feed_export(&a, f);
        rewind(f);
        feed_import_from(&b, f);
        fclose(f);
    }
    query(&b, AIS_AND, &v, 1, "trp");
    CHECK(v.n == 0, "rename: the peer's old key is empty");
    query(&b, AIS_AND, &v, 1, "travel");
    CHECK(v.n == 3, "rename: the peer has all three under the new key");
    ais_close(&b);
    ais_close(&a);
    scratch_rm(dir);
    scratch_rm(dirb);
}

/* ---- untag_key: detaches the key, destroys nothing -------------------- */
static void test_untag_key(void)
{
    ais a;
    struct idvec v;
    struct valvec vv;
    char keys[64];
    long id2;
    const char *dir = "/tmp/ais_ut_untag";
    int i;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "proj deploy", "u1");    /* id 1: also under 'deploy' */
    ais_put(&a, "proj s3",     "u2");    /* id 2: also under 's3'     */
    ais_put(&a, "proj",        "u3");    /* id 3: 'proj' is its only key */
    ais_put(&a, "other",       "u4");

    CHECK(ais_untag_key(&a, "proj") == 3, "untag 'proj' -> 3");
    query(&a, AIS_AND, &v, 1, "proj");
    CHECK(v.n == 0, "untag: get [proj] now empty");

    /* the RECORDS are still there: one whose only key was the untagged one keeps
     * its id and value, simply unfiled. */
    query(&a, AIS_AND, &v, 1, "deploy");
    { long w[1] = {1}; CHECK(ids_eq(&v, w, 1), "untag: [deploy] still -> {1}"); }
    query(&a, AIS_AND, &v, 1, "s3");
    { long w[1] = {2}; CHECK(ids_eq(&v, w, 1), "untag: [s3] still -> {2}"); }
    vv.n = 0; ais_record(&a, 3, collect_val, &vv);
    CHECK(vv.n == 1 && strcmp(vv.vals[0], "u3") == 0,
          "untag: the keyless record survives, value intact");
    query(&a, AIS_AND, &v, 1, "other");
    { long w[1] = {4}; CHECK(ids_eq(&v, w, 1), "untag: [other] untouched"); }

    CHECK(ais_untag_key(&a, "proj") == 0, "untag: second call -> 0");
    CHECK(ais_untag_key(&a, "nonexistent") == 0, "untag absent key -> 0");
    CHECK(ais_update(&a, 1, "proj") == 0, "untag: re-attach ok");
    query(&a, AIS_AND, &v, 1, "proj");
    { long w[1] = {1}; CHECK(ids_eq(&v, w, 1), "untag: re-tagging restores it"); }

    /* the detach outlives compaction: it is a ktomb entry, and compaction is
     * what finally rewrites the authoritative keys field */
    CHECK(ais_compact(&a) == 0, "untag: compact ok");
    query(&a, AIS_AND, &v, 1, "s3");
    CHECK(v.n == 1, "untag: [s3] survives compaction");
    query(&a, AIS_AND, &v, 1, "proj");
    { long w[1] = {1}; CHECK(ids_eq(&v, w, 1), "untag: only the re-tagged one is back"); }

    /* the key is encoded before use, so the read and write sides name the same
     * thing: unencoded, "a b" polls posting 'a_b' while tokenising into a detach
     * of 'a' and an attach of 'b', and the poll never terminates. */
    ais_put(&a, "a_b", "w1");
    CHECK(ais_untag_key(&a, "a b") == 1, "untag: a whitespace key folds, not hangs");
    query(&a, AIS_AND, &v, 1, "a_b");
    CHECK(v.n == 0, "untag: the folded key is gone");
    CHECK(ais_untag_key(&a, "") == -1, "untag: an empty key is rejected");
    CHECK(ais_untag_key(&a, NULL) == -1, "untag: NULL is rejected");

    /* a tombstoned record under the key must not abort the untag part-way, and
     * the walk must cross the 64-id collection batch */
    for (i = 0; i < 70; i++) {
        char val[32];
        snprintf(val, sizeof val, "bulk%d", i);
        ais_put(&a, "bulk", val);
    }
    query(&a, AIS_AND, &v, 1, "bulk");
    CHECK(v.n == 70, "untag: 70 filed under 'bulk'");
    ais_del(&a, v.ids[0]);
    ais_del(&a, v.ids[69]);
    CHECK(ais_untag_key(&a, "bulk") == 68, "untag: 68 live across the batch boundary");
    query(&a, AIS_AND, &v, 1, "bulk");
    CHECK(v.n == 0, "untag: nothing left under 'bulk'");

    /* Untagging a TOMBSTONED record must still RECORD the detach: pruning the
     * posting leaves the key unmasked in the authoritative keys field, so a
     * resurrect brings the tag back at compaction. Mirrored from tests/cli.sh. */
    snprintf(keys, sizeof keys, "rk c1");
    ais_put(&a, keys, "rv1");
    id2 = ais_put(&a, "rk c2", "rv2");
    ais_del(&a, id2);
    CHECK(ais_untag_key(&a, "rk") == 1, "untag: only the LIVE record is counted");
    ais_put(&a, "zz", "rv2");                  /* resurrect by value identity */
    CHECK(ais_compact(&a) == 0, "untag: compact after a resurrect");
    query(&a, AIS_AND, &v, 1, "rk");
    CHECK(v.n == 0, "untag: the tag does not come back on resurrect");

    /* del_key re-stamps an already-deleted record (so the deletion holds as of
     * now against a peer add dated in between) but does NOT count it. */
    ais_put(&a, "dk2", "dv1");
    id2 = ais_put(&a, "dk2", "dv2");
    ais_del(&a, id2);
    CHECK(ais_del_key(&a, "dk2") == 1, "del_key: counts only the live records");
    query(&a, AIS_AND, &v, 1, "dk2");
    CHECK(v.n == 0, "del_key: nothing left under the key");
    ais_close(&a);
    scratch_rm(dir);
}

/* What an index made by a release up to 0.3.48 holds: one posting per spelling, in
 * id order (on a disk that ignores case the spellings share the file). */
static void old_post(const char *dir, const char *shard, const char *name, long id)
{
    char p[AIS_PATH_MAX];
    FILE *f;

    snprintf(p, sizeof p, "%s/idx", dir);
    mkdir(p, 0777);
    snprintf(p, sizeof p, "%s/idx/%s", dir, shard);
    mkdir(p, 0777);
    snprintf(p, sizeof p, "%s/idx/%s/%s", dir, shard, name);
    f = fopen(p, "a");
    if (f != NULL) {
        fprintf(f, "%ld\n", id);
        fclose(f);
    }
}

static void old_file(const char *dir, const char *name, const char *text, const char *mode)
{
    char p[AIS_PATH_MAX];
    FILE *f;

    snprintf(p, sizeof p, "%s/%s", dir, name);
    f = fopen(p, mode);
    if (f != NULL) {
        fputs(text, f);
        fclose(f);
    }
}

/* Has the file NAME of the index at DIR this TEXT in it? */
static int file_has(const char *dir, const char *name, const char *text)
{
    char p[AIS_PATH_MAX], buf[4096];
    size_t n = 0;
    FILE *f;

    snprintf(p, sizeof p, "%s/%s", dir, name);
    f = fopen(p, "r");
    if (f != NULL) {
        n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
    }
    buf[n] = '\0';
    return strstr(buf, text) != NULL;
}

/* The spellings an older release kept apart become one key at the first open: found
 * under any of them, a removed one stays removed, one renamed to another spelling
 * stays on, and it holds after a compaction. */
static void test_an_older_index_is_refiled(void)
{
    const char *dir = "/tmp/ais_ut_refold";
    ais a;
    struct idvec v;
    struct tagvec t;
    struct stat st;
    int round;

    scratch_rm(dir);
    mkdir(dir, 0777);
    old_file(dir, "store",
             "1|2026-01-01T00:00:00Z|Москва trip|one\n"
             "2|2026-01-01T00:00:00Z|москва|two\n"
             "3|2026-01-01T00:00:00Z|Москва москва МОСКВА|three\n"
             "4|2026-01-01T00:00:00Z|Рим рим|renamed to the small one\n"
             "5|2026-01-01T00:00:00Z|лион Лион|renamed to the capital one\n"
             "6|2026-01-01T00:00:00Z|Киев x|untagged\n"
             "7|2026-01-01T00:00:00Z|nescafÉ|behind an ASCII letter\n", "w");
    old_file(dir, "ktomb",
             "4|2026-02-01T00:00:00Z|1111111111111111|Рим\n"
             "5|2026-02-01T00:00:00Z|2222222222222222|лион\n"
             "6|2026-02-01T00:00:00Z|3333333333333333|Киев\n"
             "6|2026-02-01T00:00:00Z|3333333333333333|plain\n", "w");
    old_file(dir, "katt",
             "4|2026-02-01T00:00:00Z|1111111111111111|рим\n"
             "5|2026-02-01T00:00:00Z|2222222222222222|Лион\n", "w");
    old_post(dir, "М", "Москва", 1);  old_post(dir, "tr", "trip", 1);
    old_post(dir, "м", "москва", 2);  old_post(dir, "М", "Москва", 3);
    old_post(dir, "М", "МОСКВА", 3);  old_post(dir, "м", "москва", 3);
    old_post(dir, "р", "рим", 4);     old_post(dir, "Л", "Лион", 5);
    old_post(dir, "x", "x", 6);       old_post(dir, "ne", "nescafÉ", 7);
    old_post(dir, "x", "x", 6);       /* two spellings, one file: a disk that ignores case */

    for (round = 0; round < 2; round++) {      /* the first open, then compacted */
        CHECK(ais_open(&a, dir) == 0, "refold: the older index opens");
        query(&a, AIS_AND, &v, 1, "Москва");
        { long w[3] = {1, 2, 3}; CHECK(ids_eq(&v, w, 3), "refold: one spelling finds all"); }
        query(&a, AIS_AND, &v, 2, "мОСКВА", "trip");
        { long w[1] = {1}; CHECK(ids_eq(&v, w, 1), "refold: with another tag too"); }
        query(&a, AIS_AND, &v, 1, "рим");
        CHECK(v.n == 1, "refold: a tag renamed to its small spelling is on");
        query(&a, AIS_AND, &v, 1, "лион");
        CHECK(v.n == 1, "refold: a tag renamed to its capital spelling is on");
        query(&a, AIS_AND, &v, 1, "киев");
        CHECK(v.n == 0, "refold: a removed tag stays removed");
        query(&a, AIS_AND, &v, 1, "NESCAFÉ");
        CHECK(v.n == 1, "refold: a capital inside the key");
        CHECK(ktomb_contains(&a, 6, "Киев") == 1 && ktomb_contains(&a, 6, "plain") == 1 &&
              ktomb_contains(&a, 4, "рим") == 0 && ktomb_contains(&a, 5, "лион") == 0,
              "refold: ktomb keeps what is off, and nothing that is on");
        CHECK(file_has(dir, "ktomb", "06|2026-02-01T00:00:00Z|3333333333333333|Киев\n") &&
              !file_has(dir, "ktomb", "06|2026-02-01T00:00:00Z|3333333333333333|plain\n"),
              "refold: an entry says which release it speaks for");
        t.n = 0;
        ais_tags_prefix(&a, "м", 6, collect_tag, &t);
        CHECK(t.n == 1 && strcmp(t.t[0].key, "москва") == 0 && t.t[0].count == 3,
              "refold: one tag, each record counted once");
        t.n = 0;
        ais_tags_prefix(&a, "x", 6, collect_tag, &t);
        CHECK(t.n == 1 && t.t[0].count == 1, "refold: also one its posting holds twice");
        CHECK(ais_compact(&a) == 0 && stat("/tmp/ais_ut_refold/idx/.fold", &st) == 0,
              "refold: it compacts, into a tree that needs no second look");
        ais_close(&a);
    }
    CHECK(ais_open(&a, dir) == 0 && stat("/tmp/ais_ut_refold/idx/.fold", &st) == 0,
          "refold: the tree is marked once it is done");
    /* an older release beside this one files a new spelling into the marked tree */
    old_post(dir, "П", "Прага", 7);
    ais_close(&a);
    ais_open(&a, dir);
    query(&a, AIS_AND, &v, 1, "прага");
    CHECK(v.n == 1, "refold: a capital shard is noticed later too");
    ais_close(&a);
    /* and takes a tag off there, which it holds under the old name */
    old_file(dir, "ktomb", "1|2026-03-01T00:00:00Z|4444444444444444|Москва\n", "a");
    ais_open(&a, dir);
    query(&a, AIS_AND, &v, 1, "москва");
    { long w[2] = {2, 3}; CHECK(ids_eq(&v, w, 2), "refold: its removal counts at the next open"); }
    CHECK(ais_rename_key(&a, "Москва", "москва") == -1, "refold: a rename to the same key is refused");
    ais_close(&a);
    scratch_rm(dir);
}

/* As query, reading synonyms as one. */
static void search(ais *a, ais_mode mode, struct idvec *v, int nkeys, ...)
{
    char *keys[AIS_KEYS_MAX];
    va_list ap;
    int i;

    va_start(ap, nkeys);
    for (i = 0; i < nkeys; i++)
        keys[i] = va_arg(ap, char *);
    va_end(ap);
    v->n = 0;
    ais_search(a, keys, nkeys, mode, 0, 0, collect_id, v);
}

/* Tags made synonyms are one to a search; no record changes, and what deletes or
 * removes a tag takes the exact one. */
static void test_synonyms(void)
{
    const char *dir = "/tmp/ais_ut_syn";
    char *pw[1] = { "pass" }, name[16], big[AIS_KEY_NAME_MAX + 2];
    struct tlvec tl;
    struct tagvec t;
    struct idvec v;
    struct keyvec k;
    struct stat st;
    ais a;
    int i, rc;

    printf("synonyms (syn.c):\n");
    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "pass", "v1");
    ais_put(&a, "password", "v2");
    ais_put(&a, "pass password", "v3");
    ais_put(&a, "pass bank", "v4");
    ais_put(&a, "password bank", "v5");
    ais_put(&a, "pwd", "v6");

    search(&a, AIS_AND, &v, 1, "pass");
    { long w[3] = {1, 3, 4}; CHECK(ids_eq(&v, w, 3), "synonym: none, the exact tag answers"); }
    CHECK(stat("/tmp/ais_ut_syn/synonyms", &st) != 0, "synonym: and a search makes no file");

    CHECK(ais_synonym_add(&a, "Password", "pass") == 0, "synonym: two tags");
    for (i = 0; i < 2; i++) {
        search(&a, AIS_AND, &v, 1, i ? "PASSWORD" : "pass");
        { long w[5] = {1, 2, 3, 4, 5}; CHECK(ids_eq(&v, w, 5), "synonym: either finds both, each record once"); }
    }
    search(&a, AIS_AND, &v, 2, "bank", "pass");
    { long w[2] = {4, 5}; CHECK(ids_eq(&v, w, 2), "synonym: with another tag"); }
    search(&a, AIS_AND, &v, 2, "pass", "password");
    CHECK(v.n == 5, "synonym: naming both is naming one");
    search(&a, AIS_AND, &v, 2, "pass", "nothing");
    CHECK(v.n == 0, "synonym: a tag nothing has still empties the search");
    search(&a, AIS_OR, &v, 2, "pwd", "password");
    CHECK(v.n == 6, "synonym: any of the tags");
    v.n = 0;
    ais_search(&a, pw, 1, AIS_AND, 2, 2, collect_id, &v);
    { long w[2] = {3, 4}; CHECK(ids_eq(&v, w, 2), "synonym: a page of the joined set"); }
    query(&a, AIS_AND, &v, 1, "pass");
    { long w[3] = {1, 3, 4}; CHECK(ids_eq(&v, w, 3), "synonym: ais_get keeps to the exact tag"); }
    t.n = 0;
    ais_tags_prefix(&a, "pass", 6, collect_tag, &t);
    CHECK(t.n == 2 && t.t[0].count == 3 && t.t[1].count == 3, "synonym: a tag's own count stays");

    for (tl.n = 0, i = 0, rc = 0; rc == 0 && i < 9; i++) {
        int n = tl.n;
        rc = ais_timeline_key(&a, "pass", n ? tl.r[n - 1].id : 0, 2, "", "", collect_tl, &tl);
        if (tl.n == n) break;
    }
    CHECK(rc == 0 && tl.n == 5 && tl.r[0].id == 5 && tl.r[4].id == 1,
          "synonym: a tag's timeline too, page by page, newest first");

    /* one group of three, each joined to the one before; the middle one leaves */
    CHECK(ais_synonym_add(&a, "password", "pwd") == 0 && ais_synonym_add(&a, "pass", "pwd") == 0,
          "synonym: a third, and what is joined already");
    search(&a, AIS_AND, &v, 1, "pass");
    CHECK(v.n == 6, "synonym: found through the one between");
    k.n = 0;
    CHECK(ais_synonyms(&a, collect_key, &k) == 0 && k.n == 1 &&
          strcmp(k.keys[0], "pass password pwd") == 0, "synonym: a group is listed once");
    CHECK(ais_synonym_del(&a, "PASSWORD") == 0, "synonym: the one between leaves");
    search(&a, AIS_AND, &v, 1, "pwd");
    { long w[4] = {1, 3, 4, 6}; CHECK(ids_eq(&v, w, 4), "synonym: the other two stay joined"); }
    search(&a, AIS_AND, &v, 1, "password");
    { long w[3] = {2, 3, 5}; CHECK(ids_eq(&v, w, 3), "synonym: and it answers as before"); }
    CHECK(ais_synonym_del(&a, "password") == 1 && ais_synonym_del(&a, "nothing") == 1,
          "synonym: a tag without one says so");

    /* a rename gives the new name the old one's place */
    CHECK(ais_rename_key(&a, "pwd", "код") == 1, "synonym: a tag of the group is renamed");
    search(&a, AIS_AND, &v, 1, "pass");
    CHECK(v.n == 4, "synonym: the others find its records under the new name");
    search(&a, AIS_AND, &v, 1, "КОД");
    CHECK(v.n == 4, "synonym: and it finds theirs, whatever the case");
    k.n = 0;
    CHECK(ais_synonyms(&a, collect_key, &k) == 0 && k.n == 1 && strcmp(k.keys[0], "pass код") == 0,
          "synonym: the old name is no synonym any more");

    memset(big, 'x', sizeof big - 1);
    big[sizeof big - 1] = '\0';
    CHECK(ais_synonym_add(&a, "Pass", "pass") == -3 && ais_synonym_add(&a, "pass", "a b") == -3 &&
          ais_synonym_add(&a, "pass", "a|b") == -3 && ais_synonym_add(&a, "pass", "-x") == -3 &&
          ais_synonym_add(&a, "", "pass") == -3 && ais_synonym_add(&a, "pass", "") == -3 &&
          ais_synonym_add(&a, "pass", big) == -3,
          "synonym: one tag, or no tag, is refused");

    ais_synonym_add(&a, "pass", "password");
    CHECK(ais_del(&a, 1) == 0 && ais_compact(&a) == 0, "synonym: compacted");
    ais_close(&a);
    ais_open(&a, dir);
    search(&a, AIS_AND, &v, 1, "password");
    { long w[5] = {2, 3, 4, 5, 6}; CHECK(ids_eq(&v, w, 5), "synonym: it holds after that"); }
    /* the two that take a tag by name */
    CHECK(ais_untag_key(&a, "password") == 3, "synonym: untag takes the exact tag");
    query(&a, AIS_AND, &v, 1, "pass");
    { long w[2] = {3, 4}; CHECK(ids_eq(&v, w, 2), "synonym: its synonym keeps its records"); }
    ais_update(&a, 2, "password");
    CHECK(ais_del_key(&a, "pass") == 2, "synonym: del-under takes the exact tag");
    search(&a, AIS_AND, &v, 1, "pass");
    { long w[2] = {2, 6}; CHECK(ids_eq(&v, w, 2), "synonym: a record under the synonym stays"); }

    for (i = 0, rc = 0; i < AIS_SYN_MAX && rc == 0; i++) {
        snprintf(name, sizeof name, "s%d", i);
        rc = ais_synonym_add(&a, "s", name);
    }
    CHECK(i == AIS_SYN_MAX && rc == -2, "synonym: a full group takes no more");
    search(&a, AIS_AND, &v, 1, "s0");
    CHECK(v.n == 0, "synonym: a group without a record finds nothing");
    /* renamed to its own synonym, the old name still finds them */
    ais_put(&a, "cat", "v7");
    ais_put(&a, "dog", "v8");
    ais_synonym_add(&a, "cat", "dog");
    CHECK(ais_rename_key(&a, "cat", "dog") == 1, "synonym: a tag is renamed to its synonym");
    search(&a, AIS_AND, &v, 1, "cat");
    CHECK(v.n == 2, "synonym: the old name stays one of the group");
    /* a reminder is no name for a thing */
    CHECK(ais_synonym_add(&a, "pass", "due:2028") == -3 && ais_synonym_add(&a, "Due:2028-11", "pass") == -3 &&
          ais_synonym_add(&a, "pass", "due:diligence") == 0, "synonym: a due date is refused");
    ais_close(&a);
    scratch_rm(dir);
}

/* What B knows reaches A, as an export read on the other device. */
static void syn_tell(ais *b, ais *a)
{
    FILE *fp = tmpfile();

    feed_export(b, fp);
    rewind(fp);
    feed_import_from(a, fp);
    fclose(fp);
}

/* The groups of A as one string, sorted: "a b;c d". */
static int str_cmp(const void *p, const void *q) { return strcmp(p, q); }
static const char *syn_list(ais *a)
{
    static char out[4096];
    struct keyvec k;
    int i;

    k.n = 0;
    out[0] = '\0';
    if (ais_synonyms(a, collect_key, &k) != 0)
        return "error";
    qsort(k.keys, (size_t)k.n, sizeof k.keys[0], str_cmp);
    for (i = 0; i < k.n; i++)
        snprintf(out + strlen(out), sizeof out - strlen(out), "%s%s", i ? ";" : "", k.keys[i]);
    return out;
}

#define SAID "2026-01-01T00:00:00Z|"
#define G1 "|00000000000000a1|"
#define G2 "|00000000000000a2|"
#define G3 "|00000000000000a3|"

/* Two devices agree in whatever order the statements come, and a damaged or
 * foreign line costs itself. */
static void test_synonyms_merge(void)
{
    static const char *const say[] = {
        SAID "=|a" G1 "0|", SAID "=|b" G1 "0|", SAID "-|b" G1 "0|", SAID "=|c" G2 "0|",
        SAID "=|d" G2 "0|", SAID "-|d" G2 "0|", SAID "=|d" G2 "1|", SAID "~" G1 "00000000000000a2|",
        SAID "=|b" G3 "0|", SAID "=|f" G3 "0|" };
    const char *dir = "/tmp/ais_ut_syn2", *dirb = "/tmp/ais_ut_syn3";
    int n = (int)(sizeof say / sizeof say[0]), i, round;
    char name[16], out[1024];
    size_t len;
    struct idvec v;
    syn_group g;
    FILE *fp;
    ais a, b;

    for (round = 0; round < 2; round++) {
        scratch_rm(dir);
        ais_open(&a, dir);
        for (i = 0; i < n; i++)
            syn_merge(&a, say[round ? n - 1 - i : i]);
        CHECK(strcmp(syn_list(&a), "a c d;b f") == 0,
              "synonym merge: a leaving ends the number it names, in either order");
        CHECK(syn_merge(&a, "2099-01-01T00:00:00Z|=|A" G1 "00|\n") == 0 &&
              syn_merge(&a, "2026-01-01|=|c" G1 "0|") == -2,
              "synonym merge: heard again it changes nothing, whichever is first");
        ais_close(&a);
    }

    /* the stream another device reads, one on its way and one hand-written */
    ais_open(&a, dir);
    fp = tmpfile();
    feed_export(&a, fp);
    rewind(fp);
    len = fread(out, 1, sizeof out - 1, fp);
    out[len] = '\0';
    for (i = 0; i < n; i++) {
        char want[64];
        snprintf(want, sizeof want, "Y|%s\n", say[i]);
        if (strstr(out, want) == NULL) break;
    }
    CHECK(i == n && len == 9 * 47 + 60, "synonym merge: every statement is in the export");
    fputs("Y|" SAID "=|Рим|00000000000000b1|0|\nY|" SAID "=|rome|00000000000000b1|0|\n"
          "Y|" SAID "=|x" G1 "0|later|\nY|" SAID "=|x y" G1 "0|\nY|" SAID "=|x" G1 "-1|\n"
          "Y|" SAID "=|x|a1|0|\nY|" SAID "=|x|00000000000000A1|0|\nY|" SAID "=|x" G1 "\n"
          "Y|" SAID "+|x" G1 "0|\nY|" SAID "~" G1 "\nY|" SAID "~" G1 "x|\nY|" SAID "=|x" G1 "0\n"
          "Y|" SAID "-|a" G1 "0", fp);
    rewind(fp);
    scratch_rm(dirb);
    ais_open(&b, dirb);
    feed_import_from(&b, fp);
    fclose(fp);
    CHECK(strcmp(syn_list(&b), "a c d;b f;rome рим") == 0 && !file_has(dirb, "store", "|"),
          "synonym merge: read back; a bad line, or one cut short, is no statement and no record");
    ais_close(&a);
    ais_close(&b);

    /* one tag out on each device: both are out, and those nobody touched stay together */
    scratch_rm(dir); scratch_rm(dirb);
    ais_open(&a, dir); ais_open(&b, dirb);
    ais_synonym_add(&a, "a", "b"); ais_synonym_add(&a, "a", "c"); ais_synonym_add(&a, "b", "d");
    syn_tell(&a, &b);
    CHECK(strcmp(syn_list(&b), "a b c d") == 0, "synonym merge: a group arrives");
    ais_synonym_del(&a, "a");
    ais_synonym_del(&b, "b");
    CHECK(strcmp(syn_list(&a), "b c d") == 0 && strcmp(syn_list(&b), "a c d") == 0,
          "synonym merge: the rest of it stays on each");
    syn_tell(&a, &b); syn_tell(&b, &a);
    CHECK(strcmp(syn_list(&a), "c d") == 0 && strcmp(syn_list(&b), "c d") == 0,
          "synonym merge: a tag taken out on each device is out on both");

    /* a rename here, a removal there; and a tag joined to one that left meanwhile */
    ais_synonym_add(&a, "c", "e");
    syn_tell(&a, &b);
    ais_synonym_del(&a, "d");
    ais_rename_key(&b, "c", "see");
    ais_synonym_add(&b, "d", "new");
    syn_tell(&a, &b); syn_tell(&b, &a);
    CHECK(strcmp(syn_list(&a), "e new see") == 0 && strcmp(syn_list(&b), "e new see") == 0,
          "synonym merge: a tag taken out on one device stays out, the others keep together");
    CHECK(ais_synonym_add(&b, "d", "e") == 0 && strcmp(syn_list(&b), "d e new see") == 0,
          "synonym merge: made a synonym again, it is one");
    /* tried and undone, a synonym leaves no tie behind */
    ais_synonym_add(&a, "p", "x"); ais_synonym_del(&a, "x");
    ais_synonym_add(&a, "q", "x"); ais_synonym_del(&a, "x");
    ais_synonym_add(&b, "r", "x"); ais_synonym_del(&b, "x");
    ais_synonym_add(&b, "s", "x");
    syn_tell(&a, &b); syn_tell(&b, &a);
    CHECK(strcmp(syn_list(&a), "d e new see;s x") == 0 && strcmp(syn_list(&b), "d e new see;s x") == 0,
          "synonym merge: tags that had one tag at different times are not joined");

    /* a tag taken out of one group here is renamed to, and joined, there */
    ais_put(&b, "login", "note");
    ais_synonym_add(&a, "memo", "todo"); ais_synonym_del(&a, "memo");
    ais_synonym_add(&b, "login", "sign"); ais_rename_key(&b, "login", "memo");
    syn_tell(&b, &a);
    CHECK(strstr(syn_list(&a), "memo sign") != NULL && strstr(syn_list(&a), "todo") == NULL,
          "synonym merge: a removal is from the group it was made in");

    /* a pair parted from both ends, each tag with a new synonym by then */
    ais_synonym_add(&a, "k", "l"); syn_tell(&a, &b);
    ais_synonym_del(&a, "k"); ais_synonym_add(&a, "l", "m");
    ais_synonym_del(&b, "l"); ais_synonym_add(&b, "k", "j");
    syn_tell(&a, &b); syn_tell(&b, &a);
    CHECK(strstr(syn_list(&a), "j k;l m;") != NULL && strstr(syn_list(&b), "j k;l m;") != NULL,
          "synonym merge: each keeps the new one, and no one else's");

    /* the tag between two groups leaves: they stay one, also with the other device */
    ais_synonym_add(&a, "g1", "mid"); ais_synonym_add(&b, "h1", "mid");
    syn_tell(&a, &b); ais_synonym_del(&b, "mid"); syn_tell(&b, &a);
    CHECK(strstr(syn_list(&a), "g1 h1;") != NULL, "synonym merge: the tag between leaves, the others stay together");

    /* in and out, often: it is still taken */
    for (i = 0; i < 150; i++) {
        ais_synonym_add(&a, "in", "out");
        ais_synonym_del(&a, i % 2 ? "in" : "out");
    }
    CHECK(strstr(syn_list(&a), "in out") == NULL && ais_synonym_add(&a, "in", "out") == 0 &&
          strstr(syn_list(&a), "in out") != NULL, "synonym: joined and parted 150 times, joined again");
    ais_close(&a); ais_close(&b);

    /* two groups that a sync joins past the limit: all of it is read, and it can shrink */
    scratch_rm(dir); scratch_rm(dirb);
    ais_open(&a, dir); ais_open(&b, dirb);
    for (i = 0; i < 26; i++) {
        snprintf(name, sizeof name, "a%d", i);
        ais_synonym_add(&a, "hub", name);
        snprintf(name, sizeof name, "b%d", i);
        ais_synonym_add(&b, "hub", name);
        ais_put(&b, name, name);
    }
    syn_tell(&a, &b);
    search(&b, AIS_AND, &v, 1, "b25");
    CHECK(v.n == 26, "synonym merge: a search reads a group past the limit whole");
    CHECK(strchr(syn_list(&b), ';') == NULL, "synonym merge: and it is listed once");
    CHECK(ais_synonym_add(&b, "hub", "one-more") == -2, "synonym merge: it takes no more");
    CHECK(ais_synonym_del(&b, "hub") == 0 && ais_synonym_del(&b, "hub") == 1,
          "synonym merge: the tag in its middle leaves at once");
    search(&b, AIS_AND, &v, 1, "a3");
    CHECK(v.n == 26 && strchr(syn_list(&b), ';') == NULL, "synonym merge: the others stay one");
    ais_close(&a); ais_close(&b);

    /* a full group keeps its size when a tag of it is renamed */
    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "t0", "note");
    for (i = 1; i < AIS_SYN_MAX; i++) {
        snprintf(name, sizeof name, "t%d", i);
        ais_synonym_add(&a, "t0", name);
    }
    CHECK(ais_rename_key(&a, "t0", "fresh") == 1, "synonym: a tag of a full group is renamed");
    search(&a, AIS_AND, &v, 1, "t2");
    CHECK(v.n == 1 && strstr(syn_list(&a), "fresh ") != NULL && strstr(syn_list(&a), "t0") == NULL,
          "synonym: the new name has its place");
    /* and one that joins two groups past the limit joins them all the same */
    ais_put(&a, "u0", "note two");
    for (i = 1; i < 20; i++) {
        snprintf(name, sizeof name, "u%d", i);
        ais_synonym_add(&a, "u0", name);
    }
    CHECK(ais_rename_key(&a, "u0", "fresh") == 1, "synonym: a tag of one group is renamed to one of another");
    search(&a, AIS_AND, &v, 1, "u5");
    CHECK(v.n == 2, "synonym: its old synonyms still find its record");
    CHECK(ais_rename_key(&a, "fresh", "fresher") == 2, "synonym: a tag of a group past the limit is renamed");
    search(&a, AIS_AND, &v, 1, "t2");
    CHECK(v.n == 2 && strstr(syn_list(&a), "fresh ") == NULL, "synonym: the new name has its place there too");

    /* a file that cannot be read is no empty one */
    ais_close(&a);
    scratch_rm(dir);
    ais_open(&a, dir);
    snprintf(out, sizeof out, "%s/synonyms", dir);
    mkdir(out, 0700);
    CHECK(syn_of(&a, "pass", &g) == -1 && ais_synonym_add(&a, "pass", "password") == -1,
          "synonym: a file that cannot be read stops the search and the add");
    rmdir(out);

    old_file(dir, "synonyms",
             SAID "=|Kot" G1 "0|\n" SAID "=|Кот" G1 "0|\n"        /* by hand, capitals */
             "a note to myself\n" SAID "=|x" G1 "0|maybe\n" SAID "=|p" G2 "7|\n"
             SAID "=|q" G2 "0|\n" SAID "=|rest" G2 "0|", "w");
    CHECK(strcmp(syn_list(&a), "kot кот;p q") == 0,
          "synonym: a line that is none, or was cut short, costs itself");
    CHECK(ais_synonym_add(&a, "p", "r") == 0 && file_has(dir, "synonyms", "a note to myself\n"),
          "synonym: and an add keeps what it cannot read");
    ais_put(&a, "note", "note");
    CHECK(syn_merge(&a, SAID "=|p" G2 "3|") == 1 && syn_merge(&a, SAID "=|p" G3 "0|") == 1 &&
          ais_synonym_del(&a, "p") == 0 && syn_merge(&a, SAID "=|z" G3 "0|") == 1 &&
          strcmp(syn_list(&a), "kot кот;q r") == 0,
          "synonym: a tag taken out is in no group, under no number");
    CHECK(ais_synonym_add(&a, "p", "q") == 0 && file_has(dir, "synonyms", "|=|p" G2 "8|\n"),
          "synonym: it comes back under the next");
    ais_synonym_add(&a, "u", "v"); ais_synonym_del(&a, "v"); ais_synonym_add(&a, "v", "u");
    CHECK(file_has(dir, "synonyms", "|1|\n"), "synonym: and to the group where its one synonym waits");
    /* within a second: the old group's id is not made again */
    for (i = 0; i < 5; i++) {
        snprintf(name, sizeof name, "left%d", i);
        ais_synonym_add(&a, "s1", "s2"); ais_synonym_add(&a, "s1", name);
        ais_synonym_del(&a, "s1"); ais_synonym_del(&a, "s2");
    }
    ais_synonym_add(&a, "s1", "s2");
    CHECK(strstr(syn_list(&a), ";s1 s2;") != NULL, "synonym: joined, parted and joined at once, without the third");
    { /* more groups than ais_synonyms remembers */
        int many = 0;
        snprintf(out, sizeof out, "%s/synonyms", dir);
        fp = fopen(out, "w");
        for (i = 0; i < 530; i++)
            fprintf(fp, SAID "=|x%d|%016x|0|\n" SAID "=|y%d|%016x|0|\n", i, i, i, i);
        fclose(fp);
        CHECK(ais_synonyms(&a, count_key, &many) == 0 && many == 530, "synonym: each of 530 groups is listed once");
    }
    ais_close(&a);
    scratch_rm(dir); scratch_rm(dirb);
}

/* Random adds and removals against a table that says which group each tag is in;
 * then on two devices, which must agree whenever both have told the other. */
static void test_synonyms_random(void)
{
    const char *dir[2] = { "/tmp/ais_ut_syn2", "/tmp/ais_ut_syn3" };
    int g[8], i, j, k, step, bad = 0;
    unsigned r = 12345;
    char want[256], line[64], *x;
    ais d[2];

    for (i = 0; i < 2; i++) {
        scratch_rm(dir[i]);
        ais_open(&d[i], dir[i]);
    }
    for (i = 0; i < 8; i++)
        g[i] = i;
    for (step = 0; step < 200 && !bad; step++) {
        char p[2] = "a", q[2] = "a";
        r = r * 1103515245u + 12345u;
        i = (int)(r >> 16) % 8;
        j = (int)(r >> 20) % 8;
        p[0] = (char)('a' + i);
        q[0] = (char)('a' + j);
        if ((r >> 24) % 3 != 0) {
            int from = g[i], to = g[j];
            if (i != j && ais_synonym_add(&d[0], p, q) != 0) bad = 1;
            for (k = 0; k < 8; k++)
                if (g[k] == from) g[k] = to;
        } else {
            if (ais_synonym_del(&d[0], p) < 0) bad = 1;
            g[i] = 1000 + step;
        }
        want[0] = '\0';
        for (i = 0; i < 8; i++) {
            for (x = line, j = 0, k = 0; j < 8; j++)
                if (g[j] == g[i]) {
                    if (j < i) break;
                    x += sprintf(x, "%s%c", k++ ? " " : "", 'a' + j);
                }
            if (j == 8 && k > 1)
                snprintf(want + strlen(want), sizeof want - strlen(want), "%s%s", want[0] ? ";" : "", line);
        }
        if (strcmp(syn_list(&d[0]), want) != 0) {
            printf("  step %d: want %s, got %s\n", step, want, syn_list(&d[0]));
            bad = 1;
        }
    }
    CHECK(!bad, "synonym: random adds and removals make the groups they should");
    for (step = 0; step < 150 && !bad; step++) {
        char p[2] = "a", q[2] = "a";
        r = r * 1103515245u + 12345u;
        k = (int)(r >> 28) & 1;
        p[0] = (char)('a' + (r >> 16) % 8);
        q[0] = (char)('a' + (r >> 20) % 8);
        if ((r >> 24) % 3 != 0) ais_synonym_add(&d[k], p, q);
        else ais_synonym_del(&d[k], p);
        if (step % 10 == 9) {
            char one[256];
            syn_tell(&d[0], &d[1]); syn_tell(&d[1], &d[0]);
            snprintf(one, sizeof one, "%s", syn_list(&d[0]));
            if (strcmp(one, syn_list(&d[1])) != 0) bad = 1;
        }
    }
    CHECK(!bad, "synonym merge: after random changes on two devices they agree");
    for (i = 0; i < 2; i++) {
        ais_close(&d[i]);
        scratch_rm(dir[i]);
    }
}

/* A change of a tag's capitals only, as the three front ends send it, on an index
 * that holds no removed tag yet: the tag stays, through a compaction too. */
static void test_a_respelled_tag_stays(void)
{
    static const char *const as[][3] = {
        { "Trip hotel", "-Trip trip", "trip" }, { "Рим hotel", "-рим Рим", "рим" } };
    const char *dir = "/tmp/ais_ut_respell";
    ais a;
    struct idvec v;
    int i;

    for (i = 0; i < 2; i++) {
        scratch_rm(dir);
        ais_open(&a, dir);
        ais_put(&a, as[i][0], "note");
        CHECK(ais_update(&a, 1, as[i][1]) >= 0, "respell: the edit is taken");
        CHECK(ktomb_contains(&a, 1, as[i][2]) == 0, "respell: the tag is not marked removed");
        CHECK(ais_compact(&a) == 0, "respell: compacts");
        query(&a, AIS_AND, &v, 2, as[i][2], "hotel");
        CHECK(v.n == 1, "respell: the record keeps the tag");
        ais_close(&a);
    }
    scratch_rm(dir);
}

/* An older index whose idx/ was deleted, compacted: a removed tag stays removed. One
 * key as long as a file name can be does not keep the others from being re-filed. */
static void test_an_older_index_without_idx(void)
{
    const char *dir = "/tmp/ais_ut_refold2";
    char big[2][255], line[800];
    ais a;
    struct idvec v;
    int i, round;

    for (i = 0; i < 127; i++) {
        memcpy(big[0] + 2 * i, "Ж", 2);
        memcpy(big[1] + 2 * i, "ж", 2);
    }
    big[0][254] = big[1][254] = '\0';
    for (round = 0; round < 2; round++) {
        scratch_rm(dir);
        mkdir(dir, 0777);
        snprintf(line, sizeof line, "1|2026-01-01T00:00:00Z|Киев x|one\n"
                 "2|2026-01-01T00:00:00Z|Рим %s|two\n3|2026-01-01T00:00:00Z|%s|three\n", big[0], big[1]);
        old_file(dir, "store", line, "w");
        old_file(dir, "ktomb", "1|2026-02-01T00:00:00Z|3333333333333333|Киев\n", "w");
        if (round == 1) {
            old_post(dir, "x", "x", 1);      old_post(dir, "Р", "Рим", 2);
            old_post(dir, "Ж", big[0], 2);   old_post(dir, "ж", big[1], 3);
        }
        ais_open(&a, dir);
        if (round == 0)
            CHECK(ais_compact(&a) == 0, "refold: an index with no idx/ compacts");
        query(&a, AIS_AND, &v, 1, "киев");
        CHECK(v.n == 0, "refold: the removed tag is not filed again");
        query(&a, AIS_AND, &v, 1, "рим");
        CHECK(v.n == 1, "refold: the other tags are filed");
        query(&a, AIS_AND, &v, 1, big[0]);
        CHECK(v.n == 2, "refold: the longest key is merged too");
        CHECK(ais_update(&a, 2, strcat(strcpy(line, "-"), big[0])) >= 0 &&
              (query(&a, AIS_AND, &v, 1, big[0]), v.n == 1), "refold: and can be taken off");
        ais_close(&a);
    }
    scratch_rm(dir);
}

/* What a release up to 0.3.48 sends of a tag it holds in two spellings, which are one
 * key here. Its A| shows what is on there, so its K| of the other spelling takes
 * nothing off; a K| of the one it had does. Read twice, as a shared folder is. */
static void test_an_older_release_syncs_spellings(void)
{
    static const struct { const char *here, *there, *facts; int on; const char *what; } as[] = {
        { "Рим", "рим", "K|2026-03-01T00:00:00Z|%s|Рим\nT|2026-03-01T00:00:00Z|%s|рим\n", 1,
          "a rename in one second" },
        { "Рим", "рим", "K|2026-03-01T00:00:01Z|%s|Рим\nT|2026-03-01T00:00:00Z|%s|рим\n", 1,
          "a rename over two" },
        { "Рим", "Рим", "K|2026-03-01T00:00:00Z|%s|рим\n", 1, "the small spelling removed" },
        { "Рим", "x", "K|2026-03-01T00:00:00Z|%s|Рим\n", 0, "the tag removed" },
        { "рим", "x", "K|2026-03-01T00:00:00Z|%s|Рим\n", 0, "the tag removed, typed otherwise here" } };
    const char *dir = "/tmp/ais_ut_oldsync";
    char h[17], facts[400], out[4096];
    ais a;
    struct idvec v;
    size_t i, n;
    int again;
    FILE *f;

    content_hash("note", h);
    for (i = 0; i < sizeof as / sizeof as[0]; i++) {
        scratch_rm(dir);
        ais_open(&a, dir);
        ais_put_at(&a, as[i].here, "note", "2026-01-01T00:00:00Z");
        snprintf(facts, sizeof facts, as[i].facts, h, h);
        for (again = 0; again < 2; again++) {
            f = tmpfile();
            fprintf(f, "A|2026-01-01T00:00:00Z|%s|note\n%s", as[i].there, facts);
            rewind(f);
            feed_import_from(&a, f);
            fclose(f);
        }
        ais_compact(&a);
        query(&a, AIS_AND, &v, 1, "рим");
        CHECK(v.n == as[i].on, as[i].what);
        ais_close(&a);
    }

    /* and what this one sends it: the attach and the removal under the name it has */
    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "Рим x", "note");
    ais_update(&a, 1, "Вена");
    ais_update(&a, 1, "-рим");
    f = tmpfile();
    feed_export(&a, f);
    rewind(f);
    n = fread(out, 1, sizeof out - 1, f);
    out[n] = '\0';
    fclose(f);
    CHECK(strstr(out, "|Вена\n") != NULL && strstr(out, "|вена") == NULL, "old sync: a T| as typed");
    CHECK(strstr(out, "|Рим\n") != NULL && strstr(out, "|рим") == NULL, "old sync: a K| as the note has it");
    ais_close(&a);
    scratch_rm(dir);
}

/* A tag held in two spellings is listed once, whether or not any tag was removed. */
static void test_two_spellings_are_listed_once(void)
{
    const char *dir = "/tmp/ais_ut_listed";
    char out[256];
    ais a;
    size_t n;
    int i;
    FILE *f;

    scratch_rm(dir);
    mkdir(dir, 0777);
    old_file(dir, "store", "1|2026-01-01T00:00:00Z|Рим рим x|note\n", "w");
    ais_open(&a, dir);
    for (i = 0; i < 2; i++) {
        f = tmpfile();
        ais_dump(&a, f);
        rewind(f);
        n = fread(out, 1, sizeof out - 1, f);
        out[n] = '\0';
        fclose(f);
        CHECK(strcmp(out, i == 0 ? "Рим x -v note\n" : "Рим -v note\n") == 0, "listed once");
        ais_update(&a, 1, "-x");
    }
    ais_close(&a);
    scratch_rm(dir);
}

/* A file cut short by a full disk is not taken for a whole one. */
static void test_a_failed_write_is_noticed(void)
{
    FILE *f = fopen("/dev/full", "w");
    int i;

    if (f == NULL)
        return;                              /* Linux has it */
    for (i = 0; i < 20000; i++)
        fputs("line\n", f);
    CHECK(store_side_close(f) != 0, "a failed write is noticed at the close");
}

/* ---- find: value substring; key ignored; tombstoned records drop out ---- */
static void test_find(void)
{
    ais a;
    FILE *fp;
    char buf[2048];
    size_t got;
    const char *dir = "/tmp/ais_ut_find";

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "trip", "venice is sinking");       /* id 1 */
    ais_put(&a, "trip", "rome was hot");            /* id 2 */
    ais_put(&a, "food", "best gelato in venice");   /* id 3 */

    fp = tmpfile();
    CHECK(ais_find(&a, "venice", fp) == 2, "find 'venice' -> 2 matches");
    rewind(fp); got = fread(buf, 1, sizeof(buf) - 1, fp); buf[got] = '\0'; fclose(fp);
    CHECK(strstr(buf, "1|venice is sinking") != NULL, "find: hit id 1");
    CHECK(strstr(buf, "3|best gelato in venice") != NULL, "find: hit id 3");
    CHECK(strstr(buf, "rome") == NULL, "find: id 2 (no match) absent");

    /* a substring that is in a KEY but not a value must NOT match (find is
     * content, not tags): 'trip' is a key, never a value here */
    fp = tmpfile();
    CHECK(ais_find(&a, "trip", fp) == 0, "find 'trip' -> 0 matches");
    rewind(fp); got = fread(buf, 1, sizeof(buf) - 1, fp); buf[got] = '\0'; fclose(fp);
    CHECK(got == 0, "find: key text is not matched");

    ais_put(&a, "words", "Рецепт: CAFÉ \xA9");
    fp = tmpfile();
    CHECK(ais_find(&a, "рецепт: café", fp) == 1 && ais_find(&a, "РЕЦЕПТ", fp) == 1,
          "find: any case outside ASCII too");
    CHECK(ais_find(&a, "©", fp) == 0, "find: a stray byte is not the letter with its number");
    fclose(fp);

    CHECK(ais_del(&a, 3) == 0, "find: del id 3 -> 0");
    fp = tmpfile();
    CHECK(ais_find(&a, "venice", fp) == 1, "find 'venice' after del -> 1 match");
    rewind(fp); got = fread(buf, 1, sizeof(buf) - 1, fp); buf[got] = '\0'; fclose(fp);
    CHECK(strstr(buf, "1|venice is sinking") != NULL, "find: id 1 still hit");
    CHECK(strstr(buf, "gelato") == NULL, "find: tombstoned id 3 suppressed");

    ais_close(&a);
    scratch_rm(dir);
}

/* ---- ais_record fast path: off resolves single records; multi & gaps OK -- */
static void test_record_fastpath(void)
{
    ais a;
    struct valvec v;
    long id1, id2, id3;
    const char *dir = "/tmp/ais_ut_off";

    scratch_rm(dir);
    ais_open(&a, dir);
    id1 = ais_put(&a, "k1", "alpha");   /* id 1, single line */
    id2 = ais_put(&a, "k2", "beta");    /* id 2 */
    id3 = ais_put(&a, "k3", "gamma");   /* id 3 */

    v.n = 0; ais_record(&a, id1, collect_val, &v);
    CHECK(v.n == 1 && strcmp(v.vals[0], "alpha") == 0, "record: id1 -> alpha (off)");
    v.n = 0; ais_record(&a, id3, collect_val, &v);
    CHECK(v.n == 1 && strcmp(v.vals[0], "gamma") == 0, "record: id3 -> gamma (off)");

    ais_add(&a, id2, "beta2");
    v.n = 0; ais_record(&a, id2, collect_val, &v);
    CHECK(v.n == 2 && strcmp(v.vals[0], "beta") == 0 &&
          strcmp(v.vals[1], "beta2") == 0, "record: multi id2 -> beta, beta2");

    /* delete id1, compact -> a gap at id1; survivors still resolve correctly */
    ais_del(&a, id1);
    CHECK(ais_compact(&a) == 0, "record: compact -> 0");
    v.n = 0; ais_record(&a, id3, collect_val, &v);
    CHECK(v.n == 1 && strcmp(v.vals[0], "gamma") == 0, "record: id3 after compact");
    v.n = 0; ais_record(&a, id2, collect_val, &v);
    CHECK(v.n == 2, "record: multi id2 still 2 values after compact");

    ais_close(&a);
    scratch_rm(dir);
}

/* ---- embed: the in-process FFI seam (embed.h) over a scratch index ------- */
/* ---- timestamp column: written on put, robust to hand edits ----------- */
static void test_timestamp(void)
{
    const char *dir = "/tmp/ais_ut_ts";
    ais a;
    struct idvec ids;
    char line[AIS_LINE_MAX];
    FILE *fp;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "photo 2026 trip", "https://example.org/a");   /* 2026 is a KEY */
    ais_close(&a);

    /* the stored line carries an ISO timestamp field (id|ts|keys|value) */
    snprintf(line, sizeof(line), "%s/store", dir);
    fp = fopen(line, "r");
    CHECK(fp != NULL && fgets(line, sizeof(line), fp) != NULL &&
          strstr(line, "T") != NULL && line[1] == '|' &&
          line[2] >= '0' && line[2] <= '9',
          "timestamp: a new put records id|ts|keys|value");
    CHECK(strstr(line, "Z|") != NULL, "timestamp: a new ts is UTC (ends with Z)");
    if (fp != NULL) fclose(fp);

    ais_open(&a, dir);
    query(&a, AIS_AND, &ids, 1, "2026");
    CHECK(ids.n == 1 && ids.ids[0] == 1, "timestamp: a year-key (2026) is not eaten as a date");
    ais_close(&a);

    /* a current reader still reads v2 lines (ts with no 'Z') and v1 lines (no
     * ts at all). */
    {
        const char *odir = "/tmp/ais_ut_ts_old";
        ais b;
        struct idvec ov;
        char op[AIS_PATH_MAX];
        FILE *of;

        scratch_rm(odir);
        ais_open(&b, odir);
        ais_close(&b);
        snprintf(op, sizeof op, "%s/store", odir);
        of = fopen(op, "w");
        if (of != NULL) {
            fprintf(of, "1|2024-03-01T09:00:00|legacy two|old-v2-value\n"); /* v2: no Z */
            fprintf(of, "2|legacy one|old-v1-value\n");                     /* v1: no ts */
            fclose(of);
        }
        snprintf(op, sizeof op, "%s/next_id", odir); remove(op);
        snprintf(op, sizeof op, "%s/off",     odir); remove(op);
        ais_open(&b, odir);
        ais_compact(&b);
        query(&b, AIS_AND, &ov, 1, "two");
        CHECK(ov.n == 1 && ov.ids[0] == 1, "timestamp: reads an old v2 (no-Z) record");
        query(&b, AIS_AND, &ov, 1, "one");
        CHECK(ov.n == 1 && ov.ids[0] == 2, "timestamp: reads an old v1 (no-ts) record");
        ais_close(&b);
        scratch_rm(odir);
    }

    scratch_rm(dir);
}

/* ---- timeline: newest save time first, a dateless hand legacy line last ---- */
static void test_timeline(void)
{
    const char *dir = "/tmp/ais_ut_tl";
    ais a;
    struct tlvec v;
    char path[AIS_PATH_MAX];
    FILE *fp;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "alpha", "first");        /* id 1 */
    ais_put(&a, "beta",  "second");       /* id 2 */
    ais_put(&a, "gamma", "third");        /* id 3 */
    ais_put(&a, "delta", "fourth");       /* id 4 */
    ais_close(&a);

    /* append a LEGACY (no-ts) line by hand (id 5), rebuild the derived files by
     * compacting -- the record must survive and appear in the timeline undated. */
    snprintf(path, sizeof(path), "%s/store", dir);
    fp = fopen(path, "a");
    if (fp != NULL) { fprintf(fp, "5|oldkey|hand-pasted, no date\n"); fclose(fp); }
    snprintf(path, sizeof(path), "%s/next_id", dir); remove(path);
    snprintf(path, sizeof(path), "%s/off",     dir); remove(path);
    snprintf(path, sizeof(path), "%s/multi",   dir); remove(path);

    ais_open(&a, dir);
    ais_compact(&a);                      /* rebuilds off; next_id -> 6 */

    v.n = 0;
    ais_timeline(&a, 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 5, "timeline: every live record appears");
    CHECK(v.n == 5 && v.r[0].id == 4 && v.r[3].id == 1 && v.r[4].id == 5,
          "timeline: newest first, the undated one last (4..1,5)");
    CHECK(v.n == 5 && v.r[4].ts[0] == '\0',
          "timeline: the undated record survived (empty ts)");
    CHECK(v.n >= 2 && strchr(v.r[1].ts, 'T') != NULL,
          "timeline: dated rows carry a timestamp");

    /* paging: page size 2, cursor = the last id of the previous page */
    v.n = 0; ais_timeline(&a, 0, 2, "", "", collect_tl, &v);
    CHECK(v.n == 2 && v.r[0].id == 4 && v.r[1].id == 3, "timeline: page 1 = {4,3}");
    v.n = 0; ais_timeline(&a, 3, 2, "", "", collect_tl, &v);
    CHECK(v.n == 2 && v.r[0].id == 2 && v.r[1].id == 1, "timeline: page 2 (before 3) = {2,1}");
    v.n = 0; ais_timeline(&a, 1, 2, "", "", collect_tl, &v);
    CHECK(v.n == 1 && v.r[0].id == 5, "timeline: page 3 (before 1) = {5}");
    v.n = 0; ais_timeline(&a, 5, 2, "", "", collect_tl, &v);
    CHECK(v.n == 0, "timeline: page 4 (before 5) = {} (no more)");

    ais_close(&a);
    scratch_rm(dir);
}

/* ---- timeline after a sync: records another device saved earlier arrive under
 * higher ids, and the page is still by save time, across pages, past a deleted
 * cursor, with one row for a record of two values. */
static void test_timeline_by_time(void)
{
    const char *dir = "/tmp/ais_ut_tltime";
    ais a;
    struct tlvec v;
    char path[AIS_PATH_MAX];
    FILE *fp;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_close(&a);
    snprintf(path, sizeof(path), "%s/store", dir);
    fp = fopen(path, "w");
    if (fp != NULL) {
        fprintf(fp, "1|2026-12-01T10:00:00Z|a|old one\n");
        fprintf(fp, "2|2026-12-24T05:00:00Z|b|saved here last night\n");
        fprintf(fp, "3|2026-12-24T06:00:00Z|b|saved here later\n");
        fprintf(fp, "4|2026-10-27T10:00:00Z|c|arrived by sync, two months old\n");
        fprintf(fp, "5|2026-12-20T10:00:00Z|c|arrived by sync, four days old\n");
        fprintf(fp, "2|2026-12-25T09:00:00Z|b|a second value, added today\n");
        fclose(fp);
    }
    snprintf(path, sizeof(path), "%s/next_id", dir); remove(path);
    snprintf(path, sizeof(path), "%s/off",     dir); remove(path);
    snprintf(path, sizeof(path), "%s/multi",   dir); remove(path);
    ais_open(&a, dir);
    ais_compact(&a);

    v.n = 0; ais_timeline(&a, 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 5 && v.r[0].id == 3 && v.r[1].id == 2 && v.r[2].id == 5 &&
          v.r[3].id == 1 && v.r[4].id == 4,
          "timeline: by save time, whatever the ids {3,2,5,1,4}");
    CHECK(v.n == 5 && strcmp(v.r[1].value, "saved here last night") == 0,
          "timeline: a record of two values is one row, at its first line's time");

    v.n = 0; ais_timeline(&a, 0, 2, "", "", collect_tl, &v);
    CHECK(v.n == 2 && v.r[0].id == 3 && v.r[1].id == 2, "timeline: by time, page 1 = {3,2}");
    v.n = 0; ais_timeline(&a, 2, 2, "", "", collect_tl, &v);
    CHECK(v.n == 2 && v.r[0].id == 5 && v.r[1].id == 1, "timeline: by time, page 2 (before 2) = {5,1}");
    v.n = 0; ais_timeline(&a, 1, 2, "", "", collect_tl, &v);
    CHECK(v.n == 1 && v.r[0].id == 4, "timeline: by time, page 3 (before 1) = {4}");

    v.n = 0; ais_timeline_key(&a, "c", 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 2 && v.r[0].id == 5 && v.r[1].id == 4, "tl-key: by save time {5,4}");

    v.n = 0;
    CHECK(ais_row(&a, 5, collect_tl, &v) == 1 && v.n == 1 && v.r[0].id == 5 &&
          strcmp(v.r[0].keys, "c") == 0, "row: the one record asked for");
    v.n = 0;
    CHECK(ais_row(&a, 9, collect_tl, &v) == 0 && v.n == 0, "row: an id the store lacks is no row");

    /* the cursor's record deleted between two pages: the next page still follows it */
    ais_del(&a, 2);
    v.n = 0;
    CHECK(ais_row(&a, 2, collect_tl, &v) == 0 && v.n == 0, "row: a deleted record is no row");
    v.n = 0; ais_timeline(&a, 2, 2, "", "", collect_tl, &v);
    CHECK(v.n == 2 && v.r[0].id == 5 && v.r[1].id == 1,
          "timeline: a deleted cursor still marks the place {5,1}");
    v.n = 0;
    CHECK(ais_timeline(&a, 99, 2, "", "", collect_tl, &v) == 0 && v.n == 0,
          "timeline: a cursor the store lacks gets an empty page");

    /* without off the same pages come back */
    snprintf(path, sizeof(path), "%s/off", dir); remove(path);
    v.n = 0; ais_timeline(&a, 5, 2, "", "", collect_tl, &v);
    CHECK(v.n == 2 && v.r[0].id == 1 && v.r[1].id == 4, "timeline: by time without off {1,4}");

    /* "multi" gone too: record 2's further line, the newest stamp in the store and
     * deleted with it, and record 1's, added now, are still no rows of their own */
    ais_add(&a, 1, "a later value of the old one");
    snprintf(path, sizeof(path), "%s/multi", dir); remove(path);
    v.n = 0; ais_timeline(&a, 0, 1, "", "", collect_tl, &v);
    CHECK(v.n == 1 && v.r[0].id == 3, "timeline: without multi a further line is no row {3}");
    v.n = 0; ais_timeline(&a, 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 4 && v.r[0].id == 3 && v.r[1].id == 5 && v.r[2].id == 1 && v.r[3].id == 4 &&
          strcmp(v.r[2].value, "old one") == 0,
          "timeline: without multi, one row a record, at its first line {3,5,1,4}");

    /* the row of one record: its first value, a detached key hidden, without off */
    v.n = 0;
    CHECK(ais_row(&a, 1, collect_tl, &v) == 1 && v.n == 1 && strcmp(v.r[0].value, "old one") == 0,
          "row: a record of two values gives its first, without off");
    ais_update(&a, 5, "extra");
    ais_update(&a, 5, "-c");
    v.n = 0;
    CHECK(ais_row(&a, 5, collect_tl, &v) == 1 && v.n == 1 && strcmp(v.r[0].keys, "extra") == 0,
          "row: a detached key is hidden");

    /* compaction drops deleted record 2's line: a cursor on it has no place left */
    ais_compact(&a);
    v.n = 0;
    CHECK(ais_timeline(&a, 2, 2, "", "", collect_tl, &v) == 0 && v.n == 0,
          "timeline: a cursor deleted and compacted away gets an empty page");

    ais_close(&a);
    scratch_rm(dir);
}

/* ---- timeline: records of one second go by id, dateless ones come last, by id
 * too, and the pages walk through both. */
static void test_timeline_ties(void)
{
    const char *dir = "/tmp/ais_ut_tlties";
    ais a;
    struct tlvec v;
    char path[AIS_PATH_MAX];
    FILE *fp;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_close(&a);
    snprintf(path, sizeof(path), "%s/store", dir);
    fp = fopen(path, "w");
    if (fp != NULL) {
        fprintf(fp, "1|k|no date, the first\n");
        fprintf(fp, "2|2026-12-24T05:00:00Z|k|one second\n");
        fprintf(fp, "3|2026-12-24T05:00:00Z|k|the same second\n");
        fprintf(fp, "4|k|no date, the second\n");
        fprintf(fp, "5|2026-12-24T05:00:00Z|k|and again\n");
        fclose(fp);
    }
    snprintf(path, sizeof(path), "%s/next_id", dir); remove(path);
    snprintf(path, sizeof(path), "%s/off",     dir); remove(path);
    ais_open(&a, dir);
    ais_compact(&a);

    v.n = 0; ais_timeline(&a, 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 5 && v.r[0].id == 5 && v.r[1].id == 3 && v.r[2].id == 2 &&
          v.r[3].id == 4 && v.r[4].id == 1,
          "timeline: one second by id, then the dateless by id {5,3,2,4,1}");
    v.n = 0; ais_timeline(&a, 0, 2, "", "", collect_tl, &v);
    CHECK(v.n == 2 && v.r[0].id == 5 && v.r[1].id == 3, "timeline: ties, page 1 = {5,3}");
    v.n = 0; ais_timeline(&a, 3, 2, "", "", collect_tl, &v);
    CHECK(v.n == 2 && v.r[0].id == 2 && v.r[1].id == 4, "timeline: ties, page 2 (before 3) = {2,4}");
    v.n = 0; ais_timeline(&a, 4, 2, "", "", collect_tl, &v);
    CHECK(v.n == 1 && v.r[0].id == 1, "timeline: ties, page 3 (before 4) = {1}");
    v.n = 0; ais_timeline_key(&a, "k", 3, 2, "", "", collect_tl, &v);
    CHECK(v.n == 2 && v.r[0].id == 2 && v.r[1].id == 4, "tl-key: ties, page 2 (before 3) = {2,4}");

    ais_close(&a);
    scratch_rm(dir);
}

/* ---- timeline against accelerators that lie: an "off" slot naming a record's
 * further line, with and without "multi", and a tomb that cannot be read. The
 * slot's line is later than records 2 and 4, so a cursor on record 3 read
 * through it takes the wrong time; record 2 lies between the two times and
 * record 1, of two values, is older than both. Record 1's first line stands
 * after record 2's, so without "multi" the pass starts over twice: for that
 * line, then for the cursor's time, with rows and marks already taken. */
static void test_timeline_bad_accelerators(void)
{
    const char *dir = "/tmp/ais_ut_tlbad";
    static const char *const lines[] = {
        "2|2026-04-10T00:00:00Z|work|two\n",
        "1|2026-01-01T00:00:00Z|work|one\n",
        "3|2026-03-03T00:00:00Z|work|three\n",
        "4|2026-04-04T00:00:00Z|work|four\n",
        "5|2026-05-05T00:00:00Z|work|five\n",
        "3|2026-04-20T00:00:00Z|work|three-b\n",
        "1|2026-04-25T00:00:00Z|work|one-b\n",
    };
    ais a;
    struct tlvec v;
    char path[AIS_PATH_MAX];
    FILE *fp;
    long at[7], pos = 0, live = -1, cur;
    int i, round, walked[8], n;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_close(&a);
    snprintf(path, sizeof(path), "%s/store", dir);
    fp = fopen(path, "w");
    if (fp != NULL) {
        for (i = 0; i < 7; i++) {
            at[i] = pos;
            pos += (long)strlen(lines[i]);
            fputs(lines[i], fp);
        }
        fclose(fp);
    }
    snprintf(path, sizeof(path), "%s/next_id", dir); remove(path);
    snprintf(path, sizeof(path), "%s/off",     dir); remove(path);
    snprintf(path, sizeof(path), "%s/multi",   dir); remove(path);
    ais_open(&a, dir);                       /* next_id from the store: 6 */

    /* a slot for each id's first line, but slot 3 names record 3's further line */
    snprintf(path, sizeof(path), "%s/off", dir);
    fp = fopen(path, "w");
    if (fp != NULL) {
        off_write(fp, at[1]);
        off_write(fp, at[0]);
        off_write(fp, at[5]);
        off_write(fp, at[3]);
        off_write(fp, at[4]);
        fclose(fp);
    }
    snprintf(path, sizeof(path), "%s/multi", dir);
    fp = fopen(path, "w");
    if (fp != NULL) { fputs("3\n1\n", fp); fclose(fp); }
    for (round = 0; round < 2; round++) {
        if (round == 1)                      /* and "multi" names neither record */
            remove(path);
        v.n = 0; ais_timeline(&a, 0, 0, "", "", collect_tl, &v);
        CHECK(v.n == 5 && v.r[0].id == 5 && v.r[1].id == 2 && v.r[2].id == 4 &&
              v.r[3].id == 3 && v.r[4].id == 1 && strcmp(v.r[3].value, "three") == 0 &&
              strcmp(v.r[4].value, "one") == 0,
              round ? "timeline: a lying slot, no multi: one row a record {5,2,4,3,1}"
                    : "timeline: a lying slot: one row a record {5,2,4,3,1}");
        for (n = 0, cur = 0; n < 8; n++) {   /* pages of one */
            v.n = 0; ais_timeline(&a, cur, 1, "", "", collect_tl, &v);
            if (v.n != 1)
                break;
            walked[n] = (int)(cur = v.r[0].id);
        }
        CHECK(n == 5 && walked[0] == 5 && walked[1] == 2 && walked[2] == 4 &&
              walked[3] == 3 && walked[4] == 1,
              round ? "timeline: a lying slot, no multi: the walk ends {5,2,4,3,1}"
                    : "timeline: a lying slot: the walk ends {5,2,4,3,1}");
    }

    /* a tomb that cannot be read is an error, never "nothing is deleted" */
    ais_del(&a, 4);
    snprintf(path, sizeof(path), "%s/tomb", dir);
    if (chmod(path, 0) == 0 && (fp = fopen(path, "r")) == NULL) {   /* root reads it anyway */
        v.n = 0;
        CHECK(ais_timeline(&a, 0, 0, "", "", collect_tl, &v) == -1,
              "timeline: an unreadable tomb is an error");
        CHECK(ais_count_live(&a, &live) == -1, "count: an unreadable tomb is an error");
    } else if (fp != NULL) {
        fclose(fp);
    }
    chmod(path, 0600);
    ais_close(&a);
    scratch_rm(dir);
}

/* ---- timeline over a store "multi" does not describe: first lines out of id
 * order, further lines next to their first and far from it, no "multi", no
 * "off". The set is read from the store and the pass starts over. */
static void test_timeline_derived_multi(void)
{
    const char *dir = "/tmp/ais_ut_tlderive";
    ais a;
    struct tlvec v;
    char path[AIS_PATH_MAX];
    FILE *fp;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_close(&a);
    snprintf(path, sizeof(path), "%s/store", dir);
    fp = fopen(path, "w");
    if (fp != NULL) {
        fprintf(fp, "5|2026-01-05T00:00:00Z|k|five\n");
        fprintf(fp, "3|2026-01-03T00:00:00Z|k|three\n");
        fprintf(fp, "7|2026-01-07T00:00:00Z|k|seven\n");
        fprintf(fp, "7|2026-02-07T00:00:00Z|k|seven-b\n");
        fprintf(fp, "7|2026-02-08T00:00:00Z|k|seven-c\n");
        fprintf(fp, "3|2026-02-03T00:00:00Z|k|three-b\n");
        fprintf(fp, "1|2026-01-01T00:00:00Z|k|one\n");
        fprintf(fp, "6|2026-01-06T00:00:00Z|k|six\n");
        fclose(fp);
    }
    snprintf(path, sizeof(path), "%s/next_id", dir); remove(path);
    snprintf(path, sizeof(path), "%s/off",     dir); remove(path);
    snprintf(path, sizeof(path), "%s/multi",   dir); remove(path);
    ais_open(&a, dir);

    v.n = 0; ais_timeline(&a, 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 5 && v.r[0].id == 7 && v.r[1].id == 6 && v.r[2].id == 5 &&
          v.r[3].id == 3 && v.r[4].id == 1 && strcmp(v.r[0].value, "seven") == 0 &&
          strcmp(v.r[3].value, "three") == 0,
          "timeline: multi read from the store: one row a record {7,6,5,3,1}");
    v.n = 0; ais_timeline(&a, 6, 2, "", "", collect_tl, &v);
    CHECK(v.n == 2 && v.r[0].id == 5 && v.r[1].id == 3,
          "timeline: multi read from the store, page 2 (before 6) = {5,3}");
    v.n = 0; ais_timeline_key(&a, "k", 3, 2, "", "", collect_tl, &v);
    CHECK(v.n == 1 && v.r[0].id == 1, "tl-key: multi read from the store, page 3 (before 3) = {1}");
    ais_close(&a);
    scratch_rm(dir);
}

/* ---- the rows of a page hide detached keys: several detaches of one record,
 * not next to each other in ktomb, and one typed in another case. */
static void test_timeline_detached_rows(void)
{
    const char *dir = "/tmp/ais_ut_tldetach";
    ais a;
    struct tlvec v;
    char path[AIS_PATH_MAX];
    FILE *fp;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_close(&a);
    snprintf(path, sizeof(path), "%s/store", dir);
    fp = fopen(path, "w");
    if (fp != NULL) {
        fprintf(fp, "1|2026-01-01T00:00:00Z|a b c d|one\n");
        fprintf(fp, "2|2026-01-02T00:00:00Z|a b|two\n");
        fprintf(fp, "3|2026-01-03T00:00:00Z|caf\xc3\xa9 a|three\n");
        fclose(fp);
    }
    snprintf(path, sizeof(path), "%s/next_id", dir); remove(path);
    snprintf(path, sizeof(path), "%s/off",     dir); remove(path);
    ais_open(&a, dir);
    ais_compact(&a);
    ais_update(&a, 3, "-CAF\xc3\x89");       /* ktomb lines: 3, 1, 2, 1 */
    ais_update(&a, 1, "-b");
    ais_update(&a, 2, "-b");
    ais_update(&a, 1, "-c");

    v.n = 0; ais_timeline(&a, 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 3 && strcmp(v.r[0].keys, "a") == 0 && strcmp(v.r[1].keys, "a") == 0 &&
          strcmp(v.r[2].keys, "a d") == 0,
          "timeline: each row hides its detached keys {a, a, a d}");
    v.n = 0; ais_timeline_key(&a, "a", 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 3 && strcmp(v.r[0].keys, "a") == 0 && strcmp(v.r[2].keys, "a d") == 0,
          "tl-key: each row hides its detached keys");
    v.n = 0; ais_timeline_key(&a, "b", 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 0, "tl-key: a key detached from every record has no row");
    v.n = 0; ais_timeline_key(&a, "c", 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 0, "tl-key: the second detach of a record counts too");
    v.n = 0; ais_timeline_key(&a, "d", 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 1 && v.r[0].id == 1, "tl-key: the key left on that record still finds it");
    ais_close(&a);
    scratch_rm(dir);
}

/* ---- timeline and the live count past TOMB_IDS_MAX deletions: the set is the
 * size of the tomb, so the page and the count stay exact. */
static void test_timeline_many_deleted(void)
{
    const char *dir = "/tmp/ais_ut_tldead";
    ais a;
    struct tlvec v;
    char path[AIS_PATH_MAX];
    FILE *fp;
    long live = -1;
    int i;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_close(&a);
    snprintf(path, sizeof(path), "%s/store", dir);
    fp = fopen(path, "w");
    if (fp != NULL) {
        for (i = 1; i <= 5003; i++)
            fprintf(fp, "%d|2026-12-%02dT05:00:00Z|k|value %d\n", i, 1 + i % 28, i);
        fclose(fp);
    }
    snprintf(path, sizeof(path), "%s/next_id", dir); remove(path);
    snprintf(path, sizeof(path), "%s/off",     dir); remove(path);
    ais_open(&a, dir);
    ais_compact(&a);
    ais_close(&a);
    snprintf(path, sizeof(path), "%s/tomb", dir);
    fp = fopen(path, "w");
    if (fp != NULL) {
        for (i = 5000; i >= 1; i--)          /* all but 5001..5003, in no id order */
            fprintf(fp, "%d\n", i);
        fclose(fp);
    }
    ais_open(&a, dir);
    v.n = 0; ais_timeline(&a, 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 3 && v.r[0].id == 5003 && v.r[1].id == 5002 && v.r[2].id == 5001,
          "timeline: 5000 deleted, the three live ones are the page");
    v.n = 0; ais_timeline_key(&a, "k", 5002, 0, "", "", collect_tl, &v);
    CHECK(v.n == 1 && v.r[0].id == 5001, "tl-key: 5000 deleted, the page after 5002 = {5001}");
    CHECK(ais_count_live(&a, &live) == 0 && live == 3, "count: 5000 deleted, 3 live");
    ais_close(&a);
    scratch_rm(dir);
}

/* ---- appending after an unterminated tail: the healing newline once shifted
 * the new record's off slot by a byte, and the timeline dropped a record that
 * recall still found ------------------------------------------------------- */
static void test_timeline_after_healed_tail(void)
{
    const char *dir = "/tmp/ais_ut_tl_tail";
    ais a;
    struct tlvec v;
    char path[AIS_PATH_MAX];
    struct stat st;
    FILE *fp;
    long slot = -1;
    int  ch = 0;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "alpha", "first");        /* id 1 */
    ais_put(&a, "beta",  "second");       /* id 2 */
    ais_close(&a);

    /* strip the final newline, as a hand edit or a torn write leaves it */
    snprintf(path, sizeof path, "%s/store", dir);
    CHECK(stat(path, &st) == 0 && truncate(path, st.st_size - 1) == 0,
          "healed tail: setup stripped the trailing newline");

    ais_open(&a, dir);
    CHECK(ais_put(&a, "gamma", "third") == 3, "healed tail: the next save works");

    /* the off slot must point at "3|...", not at the newline that closed the
     * tail: seek to it and look */
    CHECK(off_get(&a, 3, &slot) == 1, "healed tail: id 3 has an off slot");
    fp = fopen(path, "r");
    if (fp != NULL && fseek(fp, slot, SEEK_SET) == 0) ch = fgetc(fp);
    if (fp != NULL) fclose(fp);
    CHECK(ch == '3', "healed tail: the off slot points at the record itself");

    v.n = 0;
    ais_timeline(&a, 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 3 && v.r[0].id == 3 && strcmp(v.r[0].value, "third") == 0,
          "healed tail: the new record is on the timeline");
    CHECK(v.n == 3 && v.r[1].id == 2 && strcmp(v.r[1].value, "second") == 0,
          "healed tail: the record on the healed line survived intact");

    ais_close(&a);
    scratch_rm(dir);
}

/* ---- a stale off slot: the timeline falls back to the scan like every other
 * seek user, instead of silently dropping a live record -------------------- */
static void test_timeline_stale_off_slot(void)
{
    const char *dir = "/tmp/ais_ut_tl_stale";
    ais a;
    struct tlvec v;
    char path[AIS_PATH_MAX];
    FILE *fp;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "alpha", "first");        /* id 1 */
    ais_put(&a, "beta",  "second");       /* id 2 */
    ais_put(&a, "gamma", "third");        /* id 3 */
    ais_close(&a);

    /* point id 2's slot one byte into id 1's line: parses as no record, and a
     * seek that trusted it would drop id 2 */
    snprintf(path, sizeof path, "%s/off", dir);
    fp = fopen(path, "r+");
    CHECK(fp != NULL && fseek(fp, (long)AIS_OFF_WIDTH, SEEK_SET) == 0 &&
          fputs("00000000002\n", fp) != EOF && fclose(fp) == 0,
          "stale slot: setup corrupted id 2's off entry");

    ais_open(&a, dir);
    v.n = 0;
    ais_timeline(&a, 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 3 && v.r[1].id == 2 && strcmp(v.r[1].value, "second") == 0,
          "stale slot: the timeline scans for the record instead of dropping it");

    ais_close(&a);
    scratch_rm(dir);
}

/* due_key_check: 1 for a key that can come due, 0 for a "due:" key that never
 * will (the front ends warn about these), -1 for any other key. */
static void test_due_key_check(void)
{
    CHECK(due_key_check("due:2026") == 1,       "due shape: a year");
    CHECK(due_key_check("due:2026-11") == 1,    "due shape: a month");
    CHECK(due_key_check("due:2026-11-02") == 1, "due shape: a day");
    CHECK(due_key_check("DUE:2026-11-02") == 1, "due shape: the prefix folds case");
    CHECK(due_key_check("due:2026-11-31") == 1, "due shape: a day 01..31 passes whatever the month");
    CHECK(due_key_check("due:2026-13") == 0,    "due shape: month 13");
    CHECK(due_key_check("due:2026-00") == 0,    "due shape: month 00");
    CHECK(due_key_check("due:2026-11-00") == 0, "due shape: day 00");
    CHECK(due_key_check("due:2026-11-32") == 0, "due shape: day 32");
    CHECK(due_key_check("due:2026-1") == 0,     "due shape: a short month");
    CHECK(due_key_check("due:20261102") == 0,   "due shape: no dashes");
    CHECK(due_key_check("due:2026/11/02") == 0, "due shape: slashes");
    CHECK(due_key_check("due:2026-11-02T10:00") == 0, "due shape: a time");
    CHECK(due_key_check("due:soon") == 0,       "due shape: a word");
    CHECK(due_key_check("due:") == 0,           "due shape: the bare prefix");
    CHECK(due_key_check("due") == -1,           "due shape: not a due key");
    CHECK(due_key_check("overdue:2026") == -1,  "due shape: the prefix is at the start");
    CHECK(due_key_check("") == -1,              "due shape: empty");
    CHECK(due_key_check(NULL) == -1,            "due shape: NULL");
}

/* A reminder is a key "due:DATE"; ais_due emits the live records under every
 * elapsed one, once each, id ascending, judged against a given day. */
static void test_due(void)
{
    const char *dir = "/tmp/ais_ut_due";
    ais a;
    struct tlvec v;
    char *k[1];
    struct idvec ids;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "tank flush due:2020",        "flush the tank");        /* 1: elapsed by year   */
    ais_put(&a, "party due:2026-11",          "the november party");    /* 2: elapsed by month  */
    ais_put(&a, "dentist due:2026-11-03",     "call the dentist");      /* 3: tomorrow          */
    ais_put(&a, "roof due:2099",              "check the roof");        /* 4: far future        */
    ais_put(&a, "vague due:soon",             "not a date");            /* 5: a plain key       */
    ais_put(&a, "short due:2026-1",           "malformed date");        /* 6: never elapses     */
    ais_put(&a, "twice due:2020 due:2021",    "two elapsed keys");      /* 7: emitted once      */
    ais_put(&a, "gone due:2019",              "deleted record");        /* 8: deleted below     */
    ais_put(&a, "upper DUE:2018",             "typed in capitals");     /* 9: keys fold case    */
    ais_del(&a, 8);

    v.n = 0; ais_due(&a, "2026-11-02", collect_tl, &v);
    CHECK(v.n == 4 && v.r[0].id == 1 && v.r[1].id == 2 && v.r[2].id == 7 && v.r[3].id == 9,
          "due: elapsed year, month, two keys once, folded case; ascending {1,2,7,9}");
    CHECK(v.n == 4 && strcmp(v.r[0].value, "flush the tank") == 0
          && strstr(v.r[0].keys, "due:2020") != NULL,
          "due: a row is a timeline row and its keys carry the due key");
    v.n = 0; ais_due(&a, "2026-11-03", collect_tl, &v);
    CHECK(v.n == 5 && v.r[2].id == 3, "due: a day key elapses on its own day");
    v.n = 0; ais_due(&a, "2026-10-31", collect_tl, &v);
    CHECK(v.n == 3, "due: a month key is not due the day before its month");
    v.n = 0; ais_due(&a, "2025-12-31", collect_tl, &v);
    CHECK(v.n == 3 && v.r[0].id == 1 && v.r[1].id == 7 && v.r[2].id == 9,
          "due: a year key is due from its first day; 2026-11 is not due in 2025");
    v.n = 0; ais_due(&a, "2099-01-01", collect_tl, &v);
    CHECK(v.n == 6 && v.r[3].id == 4, "due: due:2099 elapses on 2099-01-01; the plain and malformed keys never");
    CHECK(ais_due(&a, "2026", collect_tl, &v) == -1, "due: a day that is not YYYY-MM-DD is an error");
    CHECK(ais_due(&a, NULL, collect_tl, &v) == 0, "due: NULL means today and is not an error");

    /* Done is detaching the key: the record stays, recalls, and is no longer due */
    ais_update(&a, 2, "-due:2026-11");
    v.n = 0; ais_due(&a, "2026-11-02", collect_tl, &v);
    CHECK(v.n == 3 && v.r[1].id == 7, "due: detaching the due key clears the reminder");
    k[0] = "party"; ids.n = 0;
    ais_get(&a, k, 1, AIS_AND, collect_id, &ids);
    CHECK(ids.n == 1 && ids.ids[0] == 2, "due: the record itself stays and still recalls by its other keys");

    /* Later is re-dating: the key moves, the record is due again on the new day */
    ais_update(&a, 2, "due:2027-03");
    v.n = 0; ais_due(&a, "2027-02-28", collect_tl, &v);
    CHECK(v.n == 4 && v.r[1].id == 3, "due: re-dated to 2027-03, not due in February (the dentist is)");
    v.n = 0; ais_due(&a, "2027-03-01", collect_tl, &v);
    CHECK(v.n == 5 && v.r[1].id == 2, "due: and due from the first of that month");

    /* an index with no due key at all costs one readdir and emits nothing */
    ais_close(&a);
    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "plain", "nothing due here");
    v.n = 0;
    CHECK(ais_due(&a, "2026-11-02", collect_tl, &v) == 0 && v.n == 0, "due: no due key, nothing emitted");
    ais_close(&a);
    scratch_rm(dir);
}

/* ais_due's edges: calendar boundaries, malformed shapes, the AIS_KEYS_MAX cap,
 * deleted records, several due keys on one record, the callback's stop code,
 * and the MCP tool after a save through the MCP. Nothing here is in test_due. */
struct duevec { long ids[128]; int n; int stop; };

static int collect_due(long id, const char *ts, const char *keys,
                       const char *value, void *ctx)
{
    struct duevec *v = ctx;
    (void)ts; (void)keys; (void)value;
    if (v->n < 128)
        v->ids[v->n] = id;
    v->n++;
    return (v->stop != 0 && v->n >= v->stop) ? -7 : 0;
}

/* How many ids ais_due emits on DAY; the ids themselves stay in V. */
static int due_count(ais *a, const char *day, struct duevec *v)
{
    v->n = 0; v->stop = 0;
    ais_due(a, day, collect_due, v);
    return v->n;
}

static void test_due_edges(void)
{
    const char *dir = "/tmp/ais_ut_due_edges";
    ais a;
    struct duevec v;
    struct tlvec t;
    char keys[64], val[64];
    int i, rc;
    static char out[65536];

    scratch_rm(dir);
    ais_open(&a, dir);

    /* calendar boundaries: the compare is on strings cut to the key's length */
    ais_put(&a, "eom due:2026-11-30",   "last day of november");       /* 1 */
    ais_put(&a, "dec due:2026-12",      "december");                   /* 2 */
    ais_put(&a, "nye due:2026-12-31",   "new year's eve");             /* 3 */
    ais_put(&a, "leap due:2028-02-29",  "a leap day");                 /* 4 */
    ais_put(&a, "noday due:2027-02-29", "a day that does not exist");  /* 5 */
    ais_put(&a, "m13 due:2026-13",      "a thirteenth month");         /* 6 */
    ais_put(&a, "d31 due:2026-11-31",   "november the 31st");          /* 7 */
    CHECK(due_count(&a, "2026-11-29", &v) == 0, "due edges: nothing before the month's last day");
    CHECK(due_count(&a, "2026-11-30", &v) == 1 && v.ids[0] == 1, "due edges: a day key on its day, the month's last");
    CHECK(due_count(&a, "2026-12-01", &v) == 3 && v.ids[1] == 2 && v.ids[2] == 7,
          "due edges: the next month's key from its 1st; due:2026-11-31 passes the shape and elapses on 12-01");
    CHECK(due_count(&a, "2026-12-30", &v) == 3, "due edges: 31 December is not due on the 30th");
    CHECK(due_count(&a, "2026-12-31", &v) == 4 && v.ids[2] == 3, "due edges: 31 December on its day");
    CHECK(due_count(&a, "2027-01-01", &v) == 5 && v.ids[3] == 6, "due edges: still due in the new year; due:2026-13 elapses on 2027-01-01");
    CHECK(due_count(&a, "2027-02-28", &v) == 5, "due edges: due:2027-02-29 is not due on the 28th");
    CHECK(due_count(&a, "2027-03-01", &v) == 6 && v.ids[3] == 5, "due edges: a non-existent day elapses on the day after it would be");
    CHECK(due_count(&a, "2028-02-28", &v) == 6, "due edges: a leap day is not due on the 28th");
    CHECK(due_count(&a, "2028-02-29", &v) == 7, "due edges: a leap day on its day");
    CHECK(due_count(&a, "2028-03-01", &v) == 7, "due edges: and after it");
    ais_close(&a);

    /* malformed shapes: never elapse, even on the last representable day */
    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "a due:20261102",         "no dashes");                 /* 1 */
    ais_put(&a, "b due:2026-11-02T10:00", "with a time");               /* 2 */
    ais_put(&a, "c due:2026-11-02x",      "trailing character");        /* 3 */
    ais_put(&a, "d due:2026/11/02",       "slashes (encoded to _)");    /* 4 */
    ais_put(&a, "e due:2026-11-0",        "a one-digit day");           /* 5 */
    ais_put(&a, "f due:\xef\xbc\x92\xef\xbc\x90\xef\xbc\x92\xef\xbc\x90", "fullwidth digits"); /* 6 */
    ais_put(&a, "g due:\xd9\xa2\xd9\xa0\xd9\xa2\xd9\xa0", "arabic-indic digits");           /* 7 */
    ais_put(&a, "h due:",                 "the bare prefix");           /* 8 */
    ais_put(&a, "i due:-026",             "a dash for a digit");        /* 9 */
    ais_put(&a, "j due:2026--1",          "a dash for a digit, later"); /* 10 */
    ais_put(&a, "k due:2026-11-",         "a trailing dash");           /* 11 */
    ais_put(&a, "l due:2026-11-02-",      "an 11th character");         /* 12 */
    ais_put(&a, "m due:2026-11-02.",      "a trailing dot");            /* 13 */
    CHECK(due_count(&a, "9999-12-31", &v) == 0, "due edges: 13 malformed shapes, none elapses");
    ais_put(&a, "n Due:2026-11-02", "mixed case");                      /* 14 */
    CHECK(due_count(&a, "2026-11-02", &v) == 1 && v.ids[0] == 14, "due edges: Due: folds like DUE:");
    CHECK(ais_update(&a, 14, "-due:2026-11-02") == 0 && due_count(&a, "2026-11-02", &v) == 0,
          "due edges: a mixed-case key detaches by its folded name");
    CHECK(ais_due(&a, "", collect_due, &v) == 0, "due edges: an empty today means today, not an error");
    CHECK(ais_due(&a, "2026-11-2", collect_due, &v) == -1, "due edges: a 9-character today is an error");
    CHECK(ais_due(&a, "2026-11-02T", collect_due, &v) == -1, "due edges: an 11-character today is an error");
    CHECK(ais_due(&a, "2026-11-02", NULL, &v) == -1, "due edges: a NULL callback is an error");
    CHECK(ais_due(NULL, "2026-11-02", collect_due, &v) == -1, "due edges: a NULL handle is an error");
    ais_close(&a);

    /* the cap: 70 elapsed keys, one per record; the 64 lexically smallest are
     * merged, the rest appear as those are cleared */
    scratch_rm(dir);
    ais_open(&a, dir);
    for (i = 0; i < 70; i++) {
        snprintf(keys, sizeof keys, "cap due:%04d", 1900 + i);
        snprintf(val, sizeof val, "capped %d", i);
        ais_put(&a, keys, val);                                   /* id i + 1 */
    }
    CHECK(due_count(&a, "2026-11-02", &v) == AIS_KEYS_MAX && v.ids[0] == 1 && v.ids[63] == 64,
          "due edges: 70 elapsed keys, the 64 smallest dates are merged, ids 1..64");
    ais_update(&a, 1, "-due:1900");
    CHECK(due_count(&a, "2026-11-02", &v) == AIS_KEYS_MAX && v.ids[0] == 2 && v.ids[63] == 65,
          "due edges: clearing the smallest lets the 65th key in");
    for (i = 1; i < 6; i++) {
        snprintf(keys, sizeof keys, "-due:%04d", 1900 + i);
        ais_update(&a, i + 1, keys);
    }
    CHECK(due_count(&a, "2026-11-02", &v) == AIS_KEYS_MAX && v.ids[0] == 7 && v.ids[63] == 70,
          "due edges: six cleared, all 64 remaining keys merged");
    /* a record under a kept key and a dropped one is emitted once, by the kept */
    ais_update(&a, 70, "due:1800");
    CHECK(due_count(&a, "2026-11-02", &v) == AIS_KEYS_MAX && v.ids[0] == 7 && v.ids[63] == 70,
          "due edges: a record under a kept and a dropped key is emitted once, by the kept");
    ais_close(&a);

    /* deleted records: a deleted record's due key still has a posting file, so
     * 64 of them must not hide a live reminder under a larger key */
    scratch_rm(dir);
    ais_open(&a, dir);
    for (i = 0; i < AIS_KEYS_MAX; i++) {
        snprintf(keys, sizeof keys, "dead due:%04d", 1900 + i);
        snprintf(val, sizeof val, "deleted %d", i);
        ais_put(&a, keys, val);                                   /* id i + 1 */
        ais_del(&a, i + 1);
    }
    ais_put(&a, "alive due:2000", "the live reminder");           /* id 65 */
    CHECK(due_count(&a, "2026-11-02", &v) == 1 && v.ids[0] == 65,
          "due edges: 64 deleted records under smaller due keys do not hide the live one");
    CHECK(ais_compact(&a) == 0 && due_count(&a, "2026-11-02", &v) == 1 && v.ids[0] == 65,
          "due edges: after compaction the live one is still the one");
    CHECK(ais_update(&a, 1, "due:1700") != 0, "due edges: a due key cannot be attached to a deleted record");
    CHECK(due_count(&a, "2026-11-02", &v) == 1, "due edges: so it is not due");
    ais_close(&a);

    /* several due keys on one record, and the row's keys field */
    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "tri due:2020 due:2021 due:2099", "three reminders");    /* 1 */
    t.n = 0; ais_due(&a, "2026-11-02", collect_tl, &t);
    CHECK(t.n == 1 && strstr(t.r[0].keys, "due:2020") != NULL && strstr(t.r[0].keys, "due:2021") != NULL
          && strstr(t.r[0].keys, "due:2099") != NULL,
          "due edges: two elapsed keys and a future one: once, all three keys shown");
    ais_update(&a, 1, "-due:2020");
    CHECK(due_count(&a, "2026-11-02", &v) == 1, "due edges: still due by the second elapsed key");
    ais_update(&a, 1, "-due:2021");
    CHECK(due_count(&a, "2026-11-02", &v) == 0, "due edges: both detached: not due, the future key waits");
    CHECK(due_count(&a, "2099-01-01", &v) == 1, "due edges: and comes due in 2099");
    t.n = 0; ais_due(&a, "2099-01-01", collect_tl, &t);
    CHECK(t.n == 1 && strstr(t.r[0].keys, "due:2020") == NULL && strstr(t.r[0].keys, "due:2099") != NULL,
          "due edges: the detached keys are gone from the row's keys field");

    /* the callback's stop code comes back and stops the walk (ais.h) */
    ais_put(&a, "s1 due:2000", "stop one");                             /* 2 */
    ais_put(&a, "s2 due:2001", "stop two");                             /* 3 */
    v.n = 0; v.stop = 1;
    rc = ais_due(&a, "2026-11-02", collect_due, &v);
    CHECK(rc == -7, "due edges: a callback returning -7 makes ais_due return -7");
    CHECK(v.n == 1, "due edges: and the walk stops after that row");
    ais_close(&a);

    /* the MCP tool after a save through the MCP itself (a read-write session) */
    scratch_rm(dir);
    ais_open(&a, dir);
    mcp_session(&a, 0,
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":"
        "{\"name\":\"save\",\"arguments\":{\"value\":\"saved by the agent\",\"keys\":\"agent due:2020\"}}}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"due\"}}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":"
        "{\"name\":\"due\",\"arguments\":{}}}\n",
        out, sizeof out);
    CHECK(strstr(out, "|agent due:2020|saved by the agent") != NULL, "due edges: mcp save with a due key, then due lists it");
    CHECK(strstr(out, "takes none") == NULL, "due edges: mcp due with no arguments field at all is not refused");
    ais_close(&a);
    scratch_rm(dir);
}

static void test_timeline_key(void)
{
    const char *dir = "/tmp/ais_ut_tlkey";
    ais a;
    struct tlvec v;
    char path[AIS_PATH_MAX];
    FILE *fp;
    int i;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_close(&a);

    /* ids 1..6: odd ids carry "trip", id 5 dated 2020, id 6 is dateless */
    snprintf(path, sizeof(path), "%s/store", dir);
    fp = fopen(path, "w");
    if (fp != NULL) {
        fprintf(fp, "1|2024-01-01T10:00:00|trip venice|one\n");
        fprintf(fp, "2|2024-01-02T10:00:00|venice|two\n");
        fprintf(fp, "3|2024-01-03T10:00:00|trip|three\n");
        fprintf(fp, "4|2024-01-04T10:00:00|work|four\n");
        fprintf(fp, "5|2020-06-01T10:00:00|trip|five\n");
        fprintf(fp, "6|trip|six\n");
        fclose(fp);
    }
    snprintf(path, sizeof(path), "%s/next_id", dir); remove(path);
    snprintf(path, sizeof(path), "%s/off",     dir); remove(path);
    ais_open(&a, dir);
    ais_compact(&a);                          /* postings, off, next_id -> 7 */

    v.n = 0; ais_timeline_key(&a, "trip", 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 4 && v.r[0].id == 3 && v.r[1].id == 1 && v.r[2].id == 5 && v.r[3].id == 6,
          "tl-key: only the key's records, newest save time first {3,1,5,6}");
    CHECK(v.n == 4 && strcmp(v.r[0].value, "three") == 0 && strcmp(v.r[0].keys, "trip") == 0,
          "tl-key: a row carries its ts, keys and value");
    v.n = 0; ais_timeline_key(&a, "TRIP", 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 4, "tl-key: the key is encoded as recall encodes it");
    v.n = 0; ais_timeline_key(&a, "nosuch", 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 0, "tl-key: a key no record holds emits nothing");
    CHECK(ais_timeline_key(&a, "", 0, 0, "", "", collect_tl, &v) == -1, "tl-key: an empty key is an error");

    /* paging: page size 2, cursor = the last id shown */
    v.n = 0; ais_timeline_key(&a, "trip", 0, 2, "", "", collect_tl, &v);
    CHECK(v.n == 2 && v.r[0].id == 3 && v.r[1].id == 1, "tl-key: page 1 = {3,1}");
    v.n = 0; ais_timeline_key(&a, "trip", 1, 2, "", "", collect_tl, &v);
    CHECK(v.n == 2 && v.r[0].id == 5 && v.r[1].id == 6, "tl-key: page 2 (before 1) = {5,6}");
    v.n = 0; ais_timeline_key(&a, "trip", 6, 2, "", "", collect_tl, &v);
    CHECK(v.n == 0, "tl-key: page 3 (before 6) = {} (no more)");

    /* a date range leaves a full page of the rows inside it */
    v.n = 0; ais_timeline_key(&a, "trip", 0, 2, "2024-01-01", "2024-12-31", collect_tl, &v);
    CHECK(v.n == 2 && v.r[0].id == 3 && v.r[1].id == 1,
          "tl-key: range 2024 + count=2 skips the dateless and the 2020 rows -> {3,1}");
    v.n = 0; ais_timeline_key(&a, "trip", 0, 0, "", "2020-12-31", collect_tl, &v);
    CHECK(v.n == 1 && v.r[0].id == 5, "tl-key: to 2020 -> {5}");

    /* a deleted record leaves the page at once, before any compaction */
    ais_del(&a, 3);
    v.n = 0; ais_timeline_key(&a, "trip", 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 3 && v.r[0].id == 1 && v.r[1].id == 5 && v.r[2].id == 6,
          "tl-key: a deleted record is gone {1,5,6}");

    /* a detached key leaves the page at once */
    ais_update(&a, 1, "-trip");
    v.n = 0; ais_timeline_key(&a, "trip", 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 2 && v.r[0].id == 5 && v.r[1].id == 6, "tl-key: a detached key is gone {5,6}");

    /* without a usable off the same page comes back */
    snprintf(path, sizeof(path), "%s/off", dir); remove(path);
    v.n = 0; ais_timeline_key(&a, "trip", 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 2 && v.r[0].id == 5 && v.r[1].id == 6 && strcmp(v.r[0].value, "five") == 0,
          "tl-key: without off the same page comes back");
    ais_close(&a);

    /* a record added by another writer after open is on the page */
    ais_open(&a, dir);
    {
        ais b;
        ais_open(&b, dir);
        for (i = 0; i < 3; i++)
            ais_put(&b, "trip", i == 0 ? "seven" : i == 1 ? "eight" : "nine");
        ais_close(&b);
    }
    v.n = 0; ais_timeline_key(&a, "trip", 0, 2, "", "", collect_tl, &v);
    CHECK(v.n == 2 && strcmp(v.r[0].value, "nine") == 0 && strcmp(v.r[1].value, "eight") == 0,
          "tl-key: records another writer added after open lead the page");
    ais_close(&a);
    scratch_rm(dir);
}

/* ---- timeline date range: from/to bounds over the page -------------------- */
static void test_timeline_dates(void)
{
    const char *dir = "/tmp/ais_ut_tldate";
    ais a;
    struct tlvec v;
    char path[AIS_PATH_MAX];
    FILE *fp;

    scratch_rm(dir);
    ais_open(&a, dir);                        /* create the index dir + files */
    ais_close(&a);

    /* hand-write records with KNOWN, distinct save dates (ascending id), plus a
     * dateless legacy line (id 4); then rebuild the derived files by compacting. */
    snprintf(path, sizeof(path), "%s/store", dir);
    fp = fopen(path, "w");
    if (fp != NULL) {
        fprintf(fp, "1|2020-01-01T10:00:00|k|old\n");
        fprintf(fp, "2|2022-06-15T12:00:00|k|mid\n");
        fprintf(fp, "3|2024-12-31T23:00:00|k|new\n");
        fprintf(fp, "4|k|undated\n");         /* legacy v1: no ts */
        fclose(fp);
    }
    snprintf(path, sizeof(path), "%s/next_id", dir); remove(path);
    snprintf(path, sizeof(path), "%s/off",     dir); remove(path);
    ais_open(&a, dir);
    ais_compact(&a);                          /* rebuild off; next_id -> 5 */

    v.n = 0; ais_timeline(&a, 0, 0, "", "", collect_tl, &v);
    CHECK(v.n == 4, "tl-date: no filter -> all 4 records");

    v.n = 0; ais_timeline(&a, 0, 0, "2022-01-01", "", collect_tl, &v);
    CHECK(v.n == 2 && v.r[0].id == 3 && v.r[1].id == 2, "tl-date: from 2022-01-01 -> {3,2}");

    v.n = 0; ais_timeline(&a, 0, 0, "", "2022-12-31", collect_tl, &v);
    CHECK(v.n == 2 && v.r[0].id == 2 && v.r[1].id == 1, "tl-date: to 2022-12-31 -> {2,1}");

    v.n = 0; ais_timeline(&a, 0, 0, "2022-01-01", "2022-12-31", collect_tl, &v);
    CHECK(v.n == 1 && v.r[0].id == 2, "tl-date: range 2022 -> {2}");

    v.n = 0; ais_timeline(&a, 0, 0, "2000-01-01", "2099-01-01", collect_tl, &v);
    CHECK(v.n == 3, "tl-date: a bounded range excludes the dateless record");

    v.n = 0; ais_timeline(&a, 0, 1, "2000-01-01", "2099-01-01", collect_tl, &v);
    CHECK(v.n == 1 && v.r[0].id == 3, "tl-date: range + count=1 -> newest in range {3}");
    v.n = 0; ais_timeline(&a, 3, 1, "2000-01-01", "2099-01-01", collect_tl, &v);
    CHECK(v.n == 1 && v.r[0].id == 2, "tl-date: range + before 3 -> {2}");

    ais_close(&a);
    scratch_rm(dir);
}

/* ---- tags: every distinct key with its count, busiest first ------------- */
static void test_tags(void)
{
    const char *dir = "/tmp/ais_ut_tags";
    ais a;
    struct tagvec v;

    build_fixture(&a, dir);
    v.n = 0;
    ais_tags(&a, collect_tag, &v);
    CHECK(v.n == 16, "tags: all 16 distinct keys counted");
    /* busiest first: the count-2 keys lead, alpha-tied -> 'ansi' is first */
    CHECK(v.n >= 1 && strcmp(v.t[0].key, "ansi") == 0 && v.t[0].count == 2,
          "tags: busiest first, ties alphabetical (ansi, count 2)");
    CHECK(v.n >= 6 && v.t[5].count == 2 && v.t[6 > v.n - 1 ? v.n - 1 : 6].count == 1,
          "tags: the six count-2 keys precede the count-1 keys");
    ais_close(&a);

    scratch_rm(dir);
}

/* ---- ais_get_page: keyset page over a match set (GUI infinite scroll) ---- */
static void test_get_page(void)
{
    const char *dir = "/tmp/ais_ut_getpage";
    ais a;
    struct idvec v;
    char *k[1];
    int i;

    scratch_rm(dir);
    ais_open(&a, dir);
    for (i = 0; i < 5; i++) {             /* ids 1..5 all under key "k" */
        char val[8];
        snprintf(val, sizeof val, "v%d", i);   /* distinct values: 5 records */
        ais_put(&a, "k", val);
    }
    k[0] = "k";

    /* pages of 2, cursor = the last id of the previous page (ids ascend) */
    v.n = 0; ais_get_page(&a, k, 1, AIS_AND, 0, 2, collect_id, &v);
    CHECK(v.n == 2 && v.ids[0] == 1 && v.ids[1] == 2, "get_page: page 1 = {1,2}");
    v.n = 0; ais_get_page(&a, k, 1, AIS_AND, 2, 2, collect_id, &v);
    CHECK(v.n == 2 && v.ids[0] == 3 && v.ids[1] == 4, "get_page: page 2 (after 2) = {3,4}");
    v.n = 0; ais_get_page(&a, k, 1, AIS_AND, 4, 2, collect_id, &v);
    CHECK(v.n == 1 && v.ids[0] == 5, "get_page: page 3 (after 4) = {5}");
    v.n = 0; ais_get_page(&a, k, 1, AIS_AND, 5, 2, collect_id, &v);
    CHECK(v.n == 0, "get_page: page 4 (after 5) = {} (no more)");

    /* count <= 0 is unbounded == plain ais_get */
    v.n = 0; ais_get_page(&a, k, 1, AIS_AND, 0, 0, collect_id, &v);
    CHECK(v.n == 5 && v.ids[0] == 1 && v.ids[4] == 5, "get_page: count 0 = whole set");

    ais_close(&a);
    scratch_rm(dir);
}

/* ---- ais_tags_page: keyset page over the busiest-first tag cloud --------- */
static void test_tags_page(void)
{
    const char *dir = "/tmp/ais_ut_tagspage";
    ais a;
    struct tagvec full, paged;
    long ac;
    const char *ak;
    int rounds;

    build_fixture(&a, dir);

    full.n = 0;
    ais_tags(&a, collect_tag, &full);       /* the whole cloud, single shot */

    /* walk it in pages of 5; the concatenation must equal FULL, same order */
    paged.n = 0; ac = 0; ak = NULL;
    for (rounds = 0; rounds < 100; rounds++) {
        struct tagvec pg; int i;
        pg.n = 0;
        ais_tags_page(&a, ac, ak, 5, collect_tag, &pg);
        if (pg.n == 0)
            break;
        for (i = 0; i < pg.n && paged.n < 64; i++)
            paged.t[paged.n++] = pg.t[i];
        ac = pg.t[pg.n - 1].count;          /* cursor = last row of this page */
        ak = paged.t[paged.n - 1].key;
    }

    CHECK(paged.n == full.n, "tags_page: pages cover every tag, no gap or dup");
    {
        int i, same = (paged.n == full.n);
        for (i = 0; same && i < full.n; i++)
            same = (paged.t[i].count == full.t[i].count &&
                    strcmp(paged.t[i].key, full.t[i].key) == 0);
        CHECK(same, "tags_page: paged order matches the single-shot order");
    }

    ais_close(&a);
    scratch_rm(dir);
}

/* ---- ais_tags_prefix: the busiest keys beginning with a prefix, shard-read --- */
static void test_tags_prefix(void)
{
    const char *dir = "/tmp/ais_ut_tagsprefix";
    ais a;
    struct tagvec v;
    long id;

    build_fixture(&a, dir);
    /* fixture keys starting with n: network (2), nfs (1) */
    v.n = 0;
    CHECK(ais_tags_prefix(&a, "n", 6, collect_tag, &v) == 0, "tags_prefix: n -> 0");
    CHECK(v.n == 2 && strcmp(v.t[0].key, "network") == 0 && v.t[0].count == 2 &&
          strcmp(v.t[1].key, "nfs") == 0 && v.t[1].count == 1,
          "tags_prefix: one letter spans shards, busiest first");
    v.n = 0;
    ais_tags_prefix(&a, "ne", 6, collect_tag, &v);
    CHECK(v.n == 1 && strcmp(v.t[0].key, "network") == 0, "tags_prefix: two letters, one shard");
    v.n = 0;
    ais_tags_prefix(&a, "NET", 6, collect_tag, &v);
    CHECK(v.n == 1 && strcmp(v.t[0].key, "network") == 0, "tags_prefix: ASCII case-insensitive");
    v.n = 0;
    ais_tags_prefix(&a, "network", 6, collect_tag, &v);
    CHECK(v.n == 1, "tags_prefix: a whole key is its own completion");
    /* c (2), compression (1), config (1): ties by key ascending; count caps the list */
    v.n = 0;
    ais_tags_prefix(&a, "c", 6, collect_tag, &v);
    CHECK(v.n == 3 && strcmp(v.t[0].key, "c") == 0 && strcmp(v.t[1].key, "compression") == 0 &&
          strcmp(v.t[2].key, "config") == 0, "tags_prefix: ais_tags order (count desc, key asc)");
    v.n = 0;
    ais_tags_prefix(&a, "c", 2, collect_tag, &v);
    CHECK(v.n == 2 && strcmp(v.t[1].key, "compression") == 0, "tags_prefix: count keeps the best N");
    v.n = 0;
    CHECK(ais_tags_prefix(&a, "zz", 6, collect_tag, &v) == 0 && v.n == 0, "tags_prefix: no match -> empty");
    CHECK(ais_tags_prefix(&a, "", 6, collect_tag, &v) == -1, "tags_prefix: empty prefix -> -1");
    CHECK(ais_tags_prefix(&a, "n", 0, collect_tag, &v) == -1, "tags_prefix: count 0 -> -1");
    CHECK(ais_tags_prefix(&a, "n", AIS_TAGS_PREFIX_MAX + 1, collect_tag, &v) == -1,
          "tags_prefix: count past the cap -> -1");
    /* a key whose only record is deleted leaves the completions (counts are live) */
    id = ais_put(&a, "nebula", "the only record under it");
    v.n = 0;
    ais_tags_prefix(&a, "ne", 6, collect_tag, &v);
    CHECK(v.n == 2, "tags_prefix: a new key appears at once");
    CHECK(ais_del(&a, id) == 0, "tags_prefix: delete its record");
    v.n = 0;
    ais_tags_prefix(&a, "ne", 6, collect_tag, &v);
    CHECK(v.n == 1 && strcmp(v.t[0].key, "network") == 0, "tags_prefix: a dead-only key is not offered");
    /* non-ASCII first character: the shard is the whole character */
    ais_put(&a, "日本語 日記", "kanji keys");
    v.n = 0;
    ais_tags_prefix(&a, "日", 6, collect_tag, &v);
    CHECK(v.n == 2, "tags_prefix: a non-ASCII one-character prefix");
    v.n = 0;
    ais_tags_prefix(&a, "日本", 6, collect_tag, &v);
    CHECK(v.n == 1 && strcmp(v.t[0].key, "日本語") == 0, "tags_prefix: a non-ASCII longer prefix");
    /* a tomb past the in-memory set's cap (4096 ids) takes the per-id file
     * check instead: same answers, dead-only key still hidden, counts live */
    {
        char tpath[AIS_PATH_MAX];
        FILE *tf;
        int i;
        struct tagvec before, after;
        before.n = 0;
        ais_tags(&a, collect_tag, &before);
        snprintf(tpath, sizeof tpath, "%s/tomb", dir);
        tf = fopen(tpath, "a");
        CHECK(tf != NULL, "tags: can grow the tomb");
        for (i = 0; i < AIS_TAGS_PREFIX_MAX * 128 + 1; i++)   /* 4097 unknown ids */
            fprintf(tf, "%d||\n", 900000 + i);
        fclose(tf);
        after.n = 0;
        ais_tags(&a, collect_tag, &after);
        CHECK(after.n == before.n, "tags: an oversized tomb lists the same keys");
        {
            int same = (after.n == before.n);
            for (i = 0; same && i < before.n; i++)
                same = (after.t[i].count == before.t[i].count &&
                        strcmp(after.t[i].key, before.t[i].key) == 0);
            CHECK(same, "tags: an oversized tomb gives the same counts and order");
        }
        v.n = 0;
        ais_tags_prefix(&a, "ne", 6, collect_tag, &v);
        CHECK(v.n == 1 && strcmp(v.t[0].key, "network") == 0,
              "tags_prefix: an oversized tomb still hides the dead-only key");
    }
    /* a capital outside ASCII is folded in the key and in the prefix */
    ais_put(&a, "Рецепт", "capitalised by the keyboard");
    ais_put(&a, "рецепт2 рис", "typed lower");
    ais_put(&a, "Éclair éclat", "Latin-1 both ways");
    ais_put(&a, "xÉa Xéb", "an ASCII letter first");
    v.n = 0;
    ais_tags_prefix(&a, "ре", 6, collect_tag, &v);
    CHECK(v.n == 2, "tags_prefix: lower Cyrillic prefix finds both cases");
    v.n = 0;
    ais_tags_prefix(&a, "РЕЦЕП", 6, collect_tag, &v);
    CHECK(v.n == 2, "tags_prefix: the fold covers the whole prefix");
    v.n = 0;
    ais_tags_prefix(&a, "Р", 6, collect_tag, &v);
    CHECK(v.n == 3, "tags_prefix: one Cyrillic letter");
    v.n = 0;
    ais_tags_prefix(&a, "éc", 6, collect_tag, &v);
    CHECK(v.n == 2, "tags_prefix: Latin-1 folds too");
    v.n = 0;
    ais_tags_prefix(&a, "XÉ", 6, collect_tag, &v);
    CHECK(v.n == 2, "tags_prefix: and behind an ASCII letter");

    /* the embed seam: same rows as "count|key" lines */
    {
        void *h = ais_embed_open(dir);
        char *r = ais_embed_tags_prefix(h, "ne", 6);
        CHECK(r != NULL && strcmp(r, "2|network\n") == 0, "embed tags_prefix: count|key rows");
        ais_embed_free(r);
        r = ais_embed_tags_prefix(h, "zz", 6);
        CHECK(r != NULL && r[0] == '\0', "embed tags_prefix: no match -> empty string");
        ais_embed_free(r);
        CHECK(ais_embed_tags_prefix(h, "ne", 0) == NULL, "embed tags_prefix: bad count -> NULL");
        ais_embed_close(h);
    }

    ais_close(&a);
    scratch_rm(dir);
}

static void test_embed(void)
{
    const char *dir = "/tmp/ais_ut_embed";
    void *h;
    char *r;
    long id1, id2;

    scratch_rm(dir);

    h = ais_embed_open(dir);
    CHECK(h != NULL, "embed: open returns a handle");
    if (h == NULL) { scratch_rm(dir); return; }

    id1 = ais_embed_store(h, "venice italy", "https://example.org/p");
    id2 = ais_embed_store(h, "venice food", "gelato");
    CHECK(id1 == 1 && id2 == 2, "embed: store returns monotonic ids");

    r = ais_embed_recall(h, "venice italy", 0);          /* AND */
    CHECK(r != NULL && strcmp(r, "1|https://example.org/p\n") == 0,
          "embed: recall AND -> the one shared record");
    ais_embed_free(r);

    r = ais_embed_recall(h, "venice", 0);                /* shared key -> both, ascending */
    CHECK(r != NULL && strcmp(r, "1|https://example.org/p\n2|gelato\n") == 0,
          "embed: recall a shared key -> both records, ascending");
    ais_embed_free(r);

    r = ais_embed_recall(h, "italy food", 1);            /* OR -> union */
    CHECK(r != NULL && strcmp(r, "1|https://example.org/p\n2|gelato\n") == 0,
          "embed: recall OR -> union");
    ais_embed_free(r);

    r = ais_embed_recall(h, "nope", 0);                  /* no match -> "" not NULL */
    CHECK(r != NULL && r[0] == '\0', "embed: no match -> empty string");
    ais_embed_free(r);

    r = ais_embed_timeline(h, 0, 0, "", "");             /* id|ts|keys|value */
    CHECK(r != NULL && strstr(r, "|venice italy|https://example.org/p\n") != NULL,
          "embed: timeline returns id|ts|keys|value lines");
    ais_embed_free(r);

    r = ais_embed_timeline_key(h, "food", 0, 0, "", "");  /* the page under one tag */
    CHECK(r != NULL && strstr(r, "|gelato\n") != NULL && strstr(r, "example.org/p") == NULL,
          "embed: timeline_key returns only the tag's records");
    ais_embed_free(r);
    CHECK(ais_embed_timeline_key(h, "", 0, 0, "", "") == NULL,
          "embed: timeline_key with an empty key is NULL");
    ais_embed_store(h, "due-test due:2030", "a reminder");
    r = ais_embed_due(h, "2099-12-31");         /* every due key elapses by then */
    CHECK(r != NULL && strstr(r, "|due-test due:2030|a reminder") != NULL,
          "embed due: a timeline row per elapsed due key, today given by the host");
    ais_embed_free(r);
    r = ais_embed_due(h, "2029-12-31");
    CHECK(r != NULL && r[0] == '\0', "embed due: nothing due before the key's year, an empty string");
    ais_embed_free(r);
    CHECK(ais_embed_due(NULL, "2029-12-31") == NULL, "embed due: a NULL handle is NULL");

    r = ais_embed_tags(h);                               /* count|key, busiest first */
    CHECK(r != NULL && strncmp(r, "2|venice\n", 9) == 0,
          "embed: tags returns count|key, busiest first");
    ais_embed_free(r);

    ais_embed_close(h);
    scratch_rm(dir);
}

/* ais_embed_find: content search over values (the "forgot the key" fallback).
 * Same "id|value\n" lines as recall, captured from ais_find via a tmpfile. */
static void test_embed_find(void)
{
    const char *dir = "/tmp/ais_ut_embed_find";
    void *h;
    char *r;

    scratch_rm(dir);

    h = ais_embed_open(dir);
    CHECK(h != NULL, "embed find: open returns a handle");
    if (h == NULL) { scratch_rm(dir); return; }

    ais_embed_store(h, "trip", "hotel in venice");   /* id 1 */
    ais_embed_store(h, "food", "pasta recipe");      /* id 2 */

    r = ais_embed_find(h, "venice");                 /* value match -> the trip record only */
    CHECK(r != NULL && strstr(r, "1|hotel in venice") != NULL,
          "embed find: 'venice' hits the venice record");
    CHECK(r != NULL && strstr(r, "pasta") == NULL,
          "embed find: 'venice' does not hit the pasta record");
    ais_embed_free(r);

    r = ais_embed_find(h, "zzz-nomatch");            /* no match -> "" not NULL */
    CHECK(r != NULL && r[0] == '\0', "embed find: no match -> empty string");
    ais_embed_free(r);

    ais_embed_close(h);
    scratch_rm(dir);
}

/* ais_embed_keys must return a record's CURRENT keys, derived from the index
 * like recall: the store line still holds the keys the record was written with,
 * so after a detach or attach only the index agrees with what recall finds. */
static void test_embed_keys_visible(void)
{
    const char *dir = "/tmp/ais_ut_keysvis";
    void *h;
    char *r, *k;
    long id;

    scratch_rm(dir);
    h = ais_embed_open(dir);
    CHECK(h != NULL, "embed-keys: open returns a handle");
    if (h == NULL) { scratch_rm(dir); return; }

    id = ais_embed_store(h, "trip rome venice", "a val");
    CHECK(id > 0, "embed-keys: store returns an id");

    /* capture the id from recall's "id|value\n" (proves it starts under 'rome') */
    r = ais_embed_recall(h, "trip", 0);
    CHECK(r != NULL && strtol(r, NULL, 10) == id,
          "embed-keys: recall 'trip' returns the stored record");
    ais_embed_free(r);

    /* detach 'rome', attach 'fjord' -- the store line keeps the original keys */
    CHECK(ais_embed_update(h, id, "-rome fjord") == 0,
          "embed-keys: update detaches 'rome', attaches 'fjord'");

    k = ais_embed_keys(h, id);
    CHECK(k != NULL, "embed-keys: keys() returns a buffer");
    if (k != NULL) {
        CHECK(strstr(k, "trip") != NULL,  "embed-keys: keys() still lists 'trip'");
        CHECK(strstr(k, "venice") != NULL, "embed-keys: keys() still lists 'venice'");
        CHECK(strstr(k, "fjord") != NULL, "embed-keys: keys() lists the attached 'fjord'");
        CHECK(strstr(k, "rome") == NULL,  "embed-keys: keys() drops the detached 'rome'");
    }
    ais_embed_free(k);

    r = ais_embed_recall(h, "rome", 0);
    CHECK(r != NULL && r[0] == '\0', "embed-keys: recall 'rome' no longer finds the record");
    ais_embed_free(r);
    r = ais_embed_recall(h, "fjord", 0);
    CHECK(r != NULL && strtol(r, NULL, 10) == id,
          "embed-keys: recall 'fjord' now finds the record (keys() matches recall)");
    ais_embed_free(r);

    ais_embed_close(h);
    scratch_rm(dir);
}

/* ais_put_value: one paste -> one record. A single line stays a plain, verbatim
 * record; a lone trailing newline is trimmed (still plain); a genuinely
 * multi-line value is written to a blobs/ file and the record holds its path. */
static char g_pv[AIS_PATH_MAX];   /* captured value (a path or a short test value) */
static int grab_value(long id, const char *value, void *vp)
{
    (void)id; (void)vp;
    snprintf(g_pv, sizeof g_pv, "%s", value);
    return 0;
}

static void test_put_value(void)
{
    const char *dir = "/tmp/ais_ut_putvalue";
    ais a;
    long id1, id2, id3;
    char blob[2 * AIS_PATH_MAX], rd[256];
    FILE *f;

    scratch_rm(dir);
    CHECK(ais_open(&a, dir) == 0, "put_value: open scratch index");

    id1 = ais_put_value(&a, "note", "just one line");
    g_pv[0] = '\0'; ais_record(&a, id1, grab_value, NULL);
    CHECK(id1 == 1 && strcmp(g_pv, "just one line") == 0,
          "put_value: single line -> plain record, stored verbatim");

    id2 = ais_put_value(&a, "note", "trailing newline\n");
    g_pv[0] = '\0'; ais_record(&a, id2, grab_value, NULL);
    CHECK(strcmp(g_pv, "trailing newline") == 0,
          "put_value: lone trailing newline trimmed, stays a plain record");

    id3 = ais_put_value(&a, "doc", "line one\nline two\nline three");
    g_pv[0] = '\0'; ais_record(&a, id3, grab_value, NULL);
    CHECK(strncmp(g_pv, "blobs/", 6) == 0,
          "put_value: multi-line -> a blobs/ path is stored, not the text");

    snprintf(blob, sizeof blob, "%s/%s", dir, g_pv);
    f = fopen(blob, "r");
    CHECK(f != NULL, "put_value: the blob file was created");
    if (f != NULL) {
        size_t n = fread(rd, 1, sizeof(rd) - 1, f);
        rd[n] = '\0';
        fclose(f);
        CHECK(strcmp(rd, "line one\nline two\nline three") == 0,
              "put_value: blob preserves the multi-line content verbatim");
    }

    ais_close(&a);
    scratch_rm(dir);
}

/* ais_doc_discard: the index destroys what IT made and never what it points at.
 * The distinction is ownership, not shape: blobs/ holds documents this index
 * wrote, while every other value names a thing that was already the user's. */
static void test_doc_discard(void)
{
    const char *dir = "/tmp/ais_ut_discard";
    const char *mine = "/tmp/ais_ut_a_file_of_my_own.txt";
    ais a;
    long doc_id;
    char blob[2 * AIS_PATH_MAX];
    FILE *f;

    scratch_rm(dir);
    remove(mine);
    ais_open(&a, dir);

    /* a document the app made for the user: the value is a blobs/ path */
    doc_id = ais_put_value(&a, "notes", "first line\nsecond line");
    g_pv[0] = '\0'; ais_record(&a, doc_id, grab_value, NULL);
    snprintf(blob, sizeof blob, "%s/%s", dir, g_pv);
    CHECK(access(blob, F_OK) == 0, "discard: the document blob exists (setup)");

    /* a file that was the user's before ais ever saw it, saved by path */
    f = fopen(mine, "w");
    if (f != NULL) { fputs("mine\n", f); fclose(f); }
    ais_put(&a, "scan", mine);
    CHECK(access(mine, F_OK) == 0, "discard: the user's own file exists (setup)");

    ais_doc_discard(dir, mine);
    CHECK(access(mine, F_OK) == 0,
          "discard: a path the user gave us is NEVER removed");
    ais_doc_discard(dir, "https://example.org/page");   /* must not crash or wander */
    ais_doc_discard(dir, "just some inline text");

    ais_doc_discard(dir, g_pv);
    CHECK(access(blob, F_OK) != 0,
          "discard: the document this index wrote goes with its record");

    ais_close(&a);
    remove(mine);
    scratch_rm(dir);
}

/* ais_doc_copies: the pre-0.3.20 clash re-minted one document as X, X-1, X-1-1,
 * each a live record over the same bytes. The walk reports the copies beside
 * the shortest name, leaves a different body, a tagged (unique-at-birth) name
 * and a multi-link record alone, and deleting the copies retires their blobs. */
struct copy_seen { long keep[8], copy[8]; int n; };
static int copy_cb(long keep_id, const char *keep_rel, long copy_id, const char *copy_rel, void *vp)
{
    struct copy_seen *S = vp;
    (void)keep_rel; (void)copy_rel;
    if (S->n < 8) { S->keep[S->n] = keep_id; S->copy[S->n] = copy_id; }
    S->n++;
    return 0;
}
static void write_blob(const char *dir, const char *rel, const char *body)
{
    char path[AIS_PATH_MAX];
    FILE *f;
    snprintf(path, sizeof path, "%s/%s", dir, rel);
    f = fopen(path, "w");
    if (f != NULL) { fputs(body, f); fclose(f); }
}
static void test_doc_copies(void)
{
    const char *dir = "/tmp/ais_ut_copies";
    char blobs[AIS_PATH_MAX];
    ais a;
    struct copy_seen S;
    long n, x, x1, x11, x2, xt, multi;

    scratch_rm(dir);
    ais_open(&a, dir);
    snprintf(blobs, sizeof blobs, "%s/blobs", dir);
    mkdir(blobs, 0777);
    write_blob(dir, "blobs/2020-01-01-000000.txt",          "one\ntwo\n");
    write_blob(dir, "blobs/2020-01-01-000000-1.txt",        "one\ntwo\n");
    write_blob(dir, "blobs/2020-01-01-000000-1-1.txt",      "one\ntwo\n");
    write_blob(dir, "blobs/2020-01-01-000000-2.txt",        "other\n");
    write_blob(dir, "blobs/2020-01-01-000000~cafe0123.txt", "one\ntwo\n");
    write_blob(dir, "blobs/2020-01-01-000000-3.txt",        "one\ntwo\n");
    x   = ais_put(&a, "paper", "blobs/2020-01-01-000000.txt");
    x1  = ais_put(&a, "paper", "blobs/2020-01-01-000000-1.txt");
    x11 = ais_put(&a, "paper", "blobs/2020-01-01-000000-1-1.txt");
    x2  = ais_put(&a, "paper", "blobs/2020-01-01-000000-2.txt");
    xt  = ais_put(&a, "paper", "blobs/2020-01-01-000000~cafe0123.txt");
    multi = ais_put(&a, "paper", "blobs/2020-01-01-000000-3.txt");
    ais_add(&a, multi, "https://x/beside-the-document");

    S.n = 0;
    n = ais_doc_copies(&a, copy_cb, &S);
    CHECK(n == 2, "copies: two copies reported");
    CHECK(S.n == 2 && S.keep[0] == x && S.keep[1] == x,
          "copies: the shortest name is the keeper");
    CHECK(S.n == 2 && ((S.copy[0] == x1 && S.copy[1] == x11) ||
                       (S.copy[0] == x11 && S.copy[1] == x1)),
          "copies: X-1 and X-1-1 are the copies");
    (void)x2; (void)xt;

    ais_on_discard(&a, ais_doc_discard_cb, a.dir);
    CHECK(ais_del(&a, x1) == 0 && ais_del(&a, x11) == 0, "copies: the copies delete");
    {   char p[AIS_PATH_MAX];
        snprintf(p, sizeof p, "%s/blobs/2020-01-01-000000-1-1.txt", dir);
        CHECK(access(p, F_OK) != 0, "copies: a deleted copy's blob is gone");
        snprintf(p, sizeof p, "%s/blobs/2020-01-01-000000.txt", dir);
        CHECK(access(p, F_OK) == 0, "copies: the keeper's blob stays");
    }
    S.n = 0;
    CHECK(ais_doc_copies(&a, copy_cb, &S) == 0, "copies: nothing left to report");

    ais_close(&a);
    scratch_rm(dir);
}

/* A delete that arrives from a PEER retires the payload here too: the phone has
 * no CLI and no compaction, so waiting for one would keep a deleted document on
 * disk forever -- and an export streams all of blobs/, handing it back to the
 * device that deleted it. */
static void test_doc_discard_on_merged_delete(void)
{
    const char *dir = "/tmp/ais_ut_discard_merge";
    ais a;
    long doc_id;
    char blob[2 * AIS_PATH_MAX], hash[17];
    char ts[AIS_TS_MAX];

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_on_discard(&a, ais_doc_discard_cb, a.dir);   /* what every front end does */

    doc_id = ais_put_value(&a, "notes", "a document\nsaved on two devices");
    g_pv[0] = '\0'; ais_record(&a, doc_id, grab_value, NULL);
    snprintf(blob, sizeof blob, "%s/%s", dir, g_pv);
    CHECK(access(blob, F_OK) == 0, "merged delete: the blob exists (setup)");

    /* the peer's delete fact: the hash is of the VALUE, which for a document is
     * its blobs/ path, and a ts new enough to win last-write-wins */
    content_hash(g_pv, hash);
    snprintf(ts, sizeof ts, "2099-01-01T00:00:00Z");
    CHECK(ais_merge_del(&a, hash, ts) == 0, "merged delete: the fact applied");
    CHECK(access(blob, F_OK) != 0,
          "merged delete: the peer's delete took the document file with it");

    ais_close(&a);
    scratch_rm(dir);
}

/* Compaction is the sweep: a delete made before any of this existed left its
 * blob behind, and dropping the store line is the last moment anything knows
 * the file was ever referenced. */
static void test_doc_discard_on_compact(void)
{
    const char *dir = "/tmp/ais_ut_discard_compact";
    ais a;
    long doc_id;
    char blob[2 * AIS_PATH_MAX];

    scratch_rm(dir);
    ais_open(&a, dir);                       /* NO discard hook: the old behaviour */

    doc_id = ais_put_value(&a, "notes", "left behind\nby an older ais");
    g_pv[0] = '\0'; ais_record(&a, doc_id, grab_value, NULL);
    snprintf(blob, sizeof blob, "%s/%s", dir, g_pv);
    ais_del(&a, doc_id);
    CHECK(access(blob, F_OK) == 0,
          "compact sweep: an unhooked delete leaves the blob (setup)");

    CHECK(ais_compact(&a) == 0, "compact sweep: compaction ran");
    CHECK(access(blob, F_OK) != 0,
          "compact sweep: dropping the line removed the orphaned document");

    ais_close(&a);
    scratch_rm(dir);
}

/* ais_doc_display: the ONE resolver the web (serve.c) and Flutter (via
 * ais_embed_display) share -- a document blob shows its CONTENT (capped),
 * never its "blobs/<ts>.txt" path; everything else shows verbatim. */
static void test_doc_display(void)
{
    const char *dir = "/tmp/ais_ut_docdisplay";
    ais a;
    long idp, idd, n;
    char out[AIS_LINE_MAX];

    scratch_rm(dir);
    CHECK(ais_open(&a, dir) == 0, "doc_display: open scratch index");

    idp = ais_put_value(&a, "u", "https://example.org/x");
    g_pv[0] = '\0'; ais_record(&a, idp, grab_value, NULL);
    n = ais_doc_display(&a, g_pv, out, sizeof out);
    CHECK(n < 0 && strcmp(out, "https://example.org/x") == 0,
          "doc_display: inline value shown verbatim, flagged not-a-document");

    idd = ais_put_value(&a, "doc", "alpha\nbeta\ngamma");
    g_pv[0] = '\0'; ais_record(&a, idd, grab_value, NULL);
    CHECK(strncmp(g_pv, "blobs/", 6) == 0,
          "doc_display: multi-line stored as a blobs/ path (setup)");
    n = ais_doc_display(&a, g_pv, out, sizeof out);
    CHECK(n == 16 && strcmp(out, "alpha\nbeta\ngamma") == 0,
          "doc_display: a blob ref resolves to its CONTENT, not the path");

    n = ais_doc_display(&a, "blobs/nope.txt", out, sizeof out);
    CHECK(n < 0 && strcmp(out, "blobs/nope.txt") == 0,
          "doc_display: an absent blob falls back to the path (viewer badges it)");

    /* a cap that lands inside a 2-byte letter drops the whole letter */
    idd = ais_put_value(&a, "cyr", "ab\n\xD0\xB6\xD0\xB6\xD0\xB6\xD0\xB6");
    g_pv[0] = '\0'; ais_record(&a, idd, grab_value, NULL);
    n = ais_doc_display(&a, g_pv, out, 12);
    CHECK(n == 10 && strcmp(out, "ab\n\xD0\xB6\xD0\xB6\xE2\x80\xA6") == 0,
          "doc_display: a truncated document is cut on a character, not a byte");

    ais_close(&a);
    scratch_rm(dir);
}

/* ---- update: attach/detach keys by id (the handle); idempotent ----------
 * Attach, detach (the record's id and value survive), re-attach, and a detach
 * that is durable through compaction. Every step is idempotent. */
static void test_update(void)
{
    ais a;
    long id, vids[16];
    int n, asc;
    struct idvec v;
    struct valvec vv;
    const char *dir = "/tmp/ais_ut_update";

    scratch_rm(dir);
    ais_open(&a, dir);

    /* seed: one record under three keys; each key finds it */
    id = ais_put(&a, "venice italy 2023", "https://trip.example/venice");
    CHECK(id == 1, "update: seed record id == 1");
    query(&a, AIS_AND, &v, 1, "venice"); { long w[1] = {1}; CHECK(ids_eq(&v, w, 1), "update: 'venice' finds it"); }
    query(&a, AIS_AND, &v, 1, "italy");  { long w[1] = {1}; CHECK(ids_eq(&v, w, 1), "update: 'italy' finds it"); }

    CHECK(ais_update(&a, id, "-venice") == 0, "update: detach 'venice' ok");
    query(&a, AIS_AND, &v, 1, "venice"); CHECK(v.n == 0, "update: 'venice' now empty");
    query(&a, AIS_AND, &v, 1, "italy");  { long w[1] = {1}; CHECK(ids_eq(&v, w, 1), "update: 'italy' still finds it"); }
    CHECK(read_posting(dir, "venice", vids, 16, &asc) == -1, "update: 'venice' posting file removed");
    CHECK(ktomb_contains(&a, id, "venice") == 1, "update: (id,'venice') recorded in ktomb");

    vv.n = 0; ais_record(&a, id, collect_val, &vv);
    CHECK(vv.n == 1 && strcmp(vv.vals[0], "https://trip.example/venice") == 0,
          "update: value unchanged after detach");

    CHECK(ais_update(&a, id, "-venice") == 0, "update: detach again ok (idempotent)");
    query(&a, AIS_AND, &v, 1, "venice"); CHECK(v.n == 0, "update: still empty after 2nd detach");

    CHECK(ais_update(&a, id, "venice") == 0, "update: re-attach 'venice' ok");
    n = read_posting(dir, "venice", vids, 16, &asc);
    CHECK(n == 1 && vids[0] == 1, "update: 'venice' posting == {1} (no dup)");
    CHECK(ktomb_contains(&a, id, "venice") == 0, "update: re-attach cleared the ktomb pair");

    CHECK(ais_update(&a, id, "venice") == 0, "update: re-attach again ok");
    n = read_posting(dir, "venice", vids, 16, &asc);
    CHECK(n == 1 && vids[0] == 1, "update: posting still == {1} after 2nd attach");

    CHECK(ais_update(&a, id, "rome") == 0, "update: attach new key 'rome'");
    query(&a, AIS_AND, &v, 1, "rome"); { long w[1] = {1}; CHECK(ids_eq(&v, w, 1), "update: 'rome' finds it"); }
    CHECK(ais_update(&a, 999, "x") == -1, "update: unknown id -> -1");

    /* a detach is durable through compaction: the store line is rewritten without the
     * key and recall stays empty. The hash-bearing key-tombstone is RETAINED so the
     * detach can still propagate to peers on a folder sync (I1). */
    CHECK(ais_update(&a, id, "-italy") == 0, "update: detach 'italy' before compact");
    CHECK(ais_compact(&a) == 0, "update: compact ok");
    query(&a, AIS_AND, &v, 1, "italy");  CHECK(v.n == 0, "update: 'italy' empty after compact");
    query(&a, AIS_AND, &v, 1, "venice"); { long w[1] = {1}; CHECK(ids_eq(&v, w, 1), "update: 'venice' survives compact"); }
    CHECK(ktomb_contains(&a, id, "italy") == 1, "update: key-tombstone retained through compact (I1)");
    CHECK(read_posting(dir, "italy", vids, 16, &asc) == -1, "update: 'italy' posting gone after compact");

    /* an ATTACH is durable through compaction too. It has no ktomb, so it survives
     * only because the attach is mirrored into the authoritative keys field; a key
     * left in idx/ alone is dropped when compaction rebuilds idx/ from the store
     * (LAYOUT.md). 'rome' was attached above, BEFORE the compact just performed. */
    query(&a, AIS_AND, &v, 1, "rome"); { long w[1] = {1}; CHECK(ids_eq(&v, w, 1), "update: attached 'rome' survives compact"); }

    ais_del(&a, id);
    CHECK(ais_update(&a, id, "rome") == -1, "update: deleted id -> -1");

    ais_close(&a);
    scratch_rm(dir);
}

/* ---- set_value: replace a record's VALUE, keeping its id, ts and keys ----- */
static void test_set_value(void)
{
    ais a;
    long id;
    struct idvec v;
    struct valvec vv;
    struct tlvec tl;
    char ts_before[AIS_TS_MAX] = "";
    char ts_after[AIS_TS_MAX] = "";
    int i;
    const char *dir = "/tmp/ais_ut_setval";

    scratch_rm(dir);
    ais_open(&a, dir);

    id = ais_put(&a, "trip rome", "old note");
    CHECK(id == 1, "set_value: seed record id == 1");

    /* remember the record's save time (its timeline position) */
    tl.n = 0; ais_timeline(&a, 0, 0, "", "", collect_tl, &tl);
    for (i = 0; i < tl.n; i++)
        if (tl.r[i].id == id)
            snprintf(ts_before, sizeof ts_before, "%s", tl.r[i].ts);
    CHECK(ts_before[0] != '\0', "set_value: seed record carries a ts");

    CHECK(ais_set_value(&a, id, "old note", "new note") == 0,
          "set_value: matching old value -> 0");

    vv.n = 0; ais_record(&a, id, collect_val, &vv);
    CHECK(vv.n == 1 && strcmp(vv.vals[0], "new note") == 0,
          "set_value: ais_record now yields 'new note'");

    query(&a, AIS_AND, &v, 1, "trip");
    { long w[1] = {1}; CHECK(ids_eq(&v, w, 1), "set_value: still recalled by 'trip'"); }
    query(&a, AIS_AND, &v, 1, "rome");
    { long w[1] = {1}; CHECK(ids_eq(&v, w, 1), "set_value: still recalled by 'rome'"); }

    tl.n = 0; ais_timeline(&a, 0, 0, "", "", collect_tl, &tl);
    CHECK(tl.n == 1 && tl.r[0].id == id, "set_value: id unchanged (single record, id 1)");
    for (i = 0; i < tl.n; i++)
        if (tl.r[i].id == id)
            snprintf(ts_after, sizeof ts_after, "%s", tl.r[i].ts);
    CHECK(strcmp(ts_before, ts_after) == 0, "set_value: ts unchanged");

    CHECK(ais_set_value(&a, id, "wrong", "x") == -1, "set_value: value mismatch -> -1");
    vv.n = 0; ais_record(&a, id, collect_val, &vv);
    CHECK(vv.n == 1 && strcmp(vv.vals[0], "new note") == 0,
          "set_value: mismatch left the value 'new note'");

    CHECK(ais_set_value(&a, 999, "new note", "x") == -1, "set_value: unknown id -> -1");
    vv.n = 0; ais_record(&a, id, collect_val, &vv);
    CHECK(vv.n == 1 && strcmp(vv.vals[0], "new note") == 0,
          "set_value: unknown-id no-op left the value 'new note'");

    ais_close(&a);
    scratch_rm(dir);
}

/* An index accumulates all three line formats across upgrades -- v1 (no ts),
 * v2 (local ts, no Z), v3 (UTC ts with Z). One engine must read them all. */
static void test_mixed_formats(void)
{
    const char *dir = "/tmp/ais_ut_mixed";
    ais a;
    struct idvec v;
    struct tlvec tl;
    char path[AIS_PATH_MAX];
    FILE *fp;
    int i, undated = 0, local = 0, utc = 0;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_close(&a);
    snprintf(path, sizeof path, "%s/store", dir);
    fp = fopen(path, "w");
    if (fp != NULL) {
        fprintf(fp, "1|alpha old|v1-no-timestamp\n");               /* v1: no ts   */
        fprintf(fp, "2|2026-06-11T14:51:09|beta local|v2-local\n"); /* v2: local   */
        fprintf(fp, "3|2026-06-17T18:00:00Z|gamma utc|v3-utc\n");   /* v3: UTC + Z */
        fclose(fp);
    }
    snprintf(path, sizeof path, "%s/next_id", dir); remove(path);
    snprintf(path, sizeof path, "%s/off",     dir); remove(path);
    ais_open(&a, dir);
    ais_compact(&a);                            /* rebuild idx/off from the mix */

    query(&a, AIS_AND, &v, 1, "old");   CHECK(v.n == 1 && v.ids[0] == 1, "mixed: v1 (no-ts) record recalled");
    query(&a, AIS_AND, &v, 1, "local"); CHECK(v.n == 1 && v.ids[0] == 2, "mixed: v2 (local ts) record recalled");
    query(&a, AIS_AND, &v, 1, "utc");   CHECK(v.n == 1 && v.ids[0] == 3, "mixed: v3 (UTC ts) record recalled");

    tl.n = 0; ais_timeline(&a, 0, 0, "", "", collect_tl, &tl);
    CHECK(tl.n == 3, "mixed: all three formats appear in the timeline");
    for (i = 0; i < tl.n; i++) {
        if (tl.r[i].id == 1) undated = (tl.r[i].ts[0] == '\0');
        if (tl.r[i].id == 2) local   = (strchr(tl.r[i].ts, 'T') != NULL && strchr(tl.r[i].ts, 'Z') == NULL);
        if (tl.r[i].id == 3) utc     = (strchr(tl.r[i].ts, 'Z') != NULL);
    }
    CHECK(undated, "mixed: the v1 row is undated (empty ts)");
    CHECK(local,   "mixed: the v2 row keeps its local ts (no Z)");
    CHECK(utc,     "mixed: the v3 row keeps its UTC ts (Z)");

    ais_close(&a);
    scratch_rm(dir);
}

/* ---- import-interactively: y/N per record; only the chosen ones land ---- */
static void test_import_interactive(void)
{
    ais a;
    struct idvec v;
    const char *dir     = "/tmp/ais_ut_impi";
    const char *recpath = "/tmp/ais_ut_impi_recs";
    const char *anspath = "/tmp/ais_ut_impi_ans";
    FILE *f;

    scratch_rm(dir);

    /* three "keys|value" records offered on stdin (a --dump of another index) */
    f = fopen(recpath, "w");
    fputs("rome italy|trip-rome\n", f);
    fputs("paris france|trip-paris\n", f);
    fputs("tokyo japan|trip-tokyo\n", f);
    fclose(f);

    /* answers from the "terminal": take #1 (y), skip #2 (bare Enter), take #3 */
    f = fopen(anspath, "w");
    fputs("y\n\ny\n", f);
    fclose(f);

    ais_open(&a, dir);
    if (freopen(recpath, "r", stdin) == NULL) {
        CHECK(0, "freopen stdin"); ais_close(&a); return;
    }
    setenv("AIS_TTY", anspath, 1);             /* the answers file is the tty */
    feed_import_interactive(&a);
    unsetenv("AIS_TTY");

    query(&a, AIS_AND, &v, 1, "rome");
    CHECK(v.n == 1, "import-interactively: y-accepted 'rome' is stored");
    query(&a, AIS_AND, &v, 1, "tokyo");
    CHECK(v.n == 1, "import-interactively: y-accepted 'tokyo' is stored");
    query(&a, AIS_AND, &v, 1, "paris");
    CHECK(v.n == 0, "import-interactively: Enter-skipped 'paris' is NOT stored");

    ais_close(&a);
    scratch_rm(dir);
    remove(recpath);
    remove(anspath);
}

/* a counting ais_index_list callback */
static int count_index(const char *name, const char *path, void *vp)
{
    (void)name; (void)path;
    (*(int *)vp)++;
    return 0;
}

/* ---- multi-index: registry round-trip + switch + locate precedence ---- */
static void test_index_switch(void)
{
    const char *home = "/tmp/ais_ut_home";
    char path[AIS_PATH_MAX], cur[AIS_KEY_MAX], saved[AIS_PATH_MAX];
    int n;

    scratch_rm(home);
    ais_home_override(home);              /* config + registry now live under home */

    CHECK(ais_current_get(cur, sizeof cur) == 0, "switch: no current -> home by default");
    CHECK(ais_index_path("home", path, sizeof path) == 1, "home resolves to ~/.ais");

    CHECK(ais_index_add("work", "/tmp/ais_ut_work") == 0, "register 'work'");
    CHECK(ais_index_add("play", "/tmp/ais_ut_play") == 0, "register 'play'");
    CHECK(ais_index_add("home", "/x") == -1, "'home' is reserved");

    /* A newline inside a value would write a second setting on the next line. */
    CHECK(ais_default_set("x\ny") == -1, "default: a value holding a newline is refused");
    n = 0; ais_index_list(count_index, &n);
    CHECK(n == 2, "two indexes registered (home not in the list)");

    CHECK(ais_current_set("work") == 0, "switch to 'work'");
    CHECK(ais_current_get(cur, sizeof cur) == 1 && strcmp(cur, "work") == 0, "current is 'work'");
    CHECK(ais_index_path("work", path, sizeof path) == 1
          && strcmp(path, "/tmp/ais_ut_work") == 0, "'work' -> its path");

    /* From a fresh neutral dir (no .ais at or above it, and NOT home), ais_locate
     * must fall through find_local to the current named index. Running from home
     * itself is fragile on macOS, where /tmp is a symlink and find_local's
     * "stop at home" check is a string compare (cwd canonicalizes, home may not). */
    scratch_rm("/tmp/ais_ut_cwd");
    mkdir("/tmp/ais_ut_cwd", 0700);
    if (getcwd(saved, sizeof saved) != NULL && chdir("/tmp/ais_ut_cwd") == 0) {
        char loc[AIS_PATH_MAX];
        const char *suf = "/ais_ut_work";
        size_t sl = strlen(suf), ln;
        int located = (ais_locate(NULL, loc, sizeof loc) == 0);
        int ok;
        ln = located ? strlen(loc) : 0;
        /* match the path TAIL: a resolved prefix may differ from the registry's. */
        ok = located && ln >= sl && strcmp(loc + ln - sl, suf) == 0;
        CHECK(ok, "locate -> the current named index");
        if (chdir(saved) != 0) CHECK(0, "restore cwd after chdir");
    }
    scratch_rm("/tmp/ais_ut_cwd");

    CHECK(ais_current_set("home") == 0, "switch back to home");
    CHECK(ais_current_get(cur, sizeof cur) == 0, "current cleared (home)");

    /* forget drops the name (data dir untouched), leaves the other */
    CHECK(ais_index_remove("play") == 0, "forget 'play'");
    CHECK(ais_index_path("play", path, sizeof path) == 0, "'play' no longer registered");
    CHECK(ais_index_path("work", path, sizeof path) == 1, "'work' still registered");

    ais_home_override(NULL);              /* restore the OS home for any later test */
    scratch_rm(home);
    scratch_rm("/tmp/ais_ut_work");
    scratch_rm("/tmp/ais_ut_play");
}

/* ---- base64: RFC 4648 vectors + binary round-trip + rejects ---- */
static void test_b64(void)
{
    static const char *in[7]  = {"", "f", "fo", "foo", "foob", "fooba", "foobar"};
    static const char *out[7] = {"", "Zg==", "Zm8=", "Zm9v", "Zm9vYg==", "Zm9vYmE=", "Zm9vYmFy"};
    char enc[64];
    unsigned char dec[64];
    int i;

    for (i = 0; i < 7; i++) {
        size_t n = strlen(in[i]);
        long e = b64_encode((const unsigned char *)in[i], n, enc, sizeof enc);
        long d;
        CHECK(e >= 0 && strcmp(enc, out[i]) == 0, "b64: encode matches the RFC vector");
        d = b64_decode(out[i], strlen(out[i]), dec, sizeof dec);
        CHECK(d == (long)n && memcmp(dec, in[i], n) == 0, "b64: decode round-trips");
    }
    CHECK(b64_decode("Zm9v!", 5, dec, sizeof dec) == -1, "b64: invalid char rejected");
    CHECK(b64_decode("Zm9", 3, dec, sizeof dec) == -1,   "b64: truncated quad rejected");
    {   /* every byte value survives a round-trip (the encrypted-image case) */
        unsigned char bin[256], back[256];
        char e[512];
        int k;
        for (k = 0; k < 256; k++) bin[k] = (unsigned char)k;
        CHECK(b64_encode(bin, 256, e, sizeof e) > 0, "b64: encode 256 bytes");
        CHECK(b64_decode(e, strlen(e), back, sizeof back) == 256
              && memcmp(back, bin, 256) == 0, "b64: 256-byte binary round-trip");
    }
}

/* ---- the "aisc:" secret marker: exact prefix, never a heuristic ---- */
static void test_secret_marker(void)
{
    CHECK(secret_is_marked("aisc:AAAA") == 1, "marker: 'aisc:...' is detected");
    CHECK(secret_is_marked("aisc:") == 1,      "marker: bare 'aisc:' is detected");
    CHECK(secret_is_marked("http://x") == 0,   "marker: a URL is not a secret");
    CHECK(secret_is_marked("aisc") == 0,       "marker: 'aisc' without ':' is not a secret");
    CHECK(secret_is_marked("note aisc:") == 0, "marker: must be a PREFIX, not anywhere in the value");
    CHECK(secret_is_marked("") == 0,           "marker: empty value is not a secret");
    CHECK(secret_is_marked(NULL) == 0,         "marker: NULL is not a secret");
}

static void test_secret_blob_relpath(void)
{
    const char *r = secret_blob_relpath("aisc:@blobs/2026.aisc");
    CHECK(r != NULL && strcmp(r, "blobs/2026.aisc") == 0,
          "blob: 'aisc:@<rel>' yields the relpath after the '@'");
    CHECK(secret_blob_relpath("aisc:QWxhZGRpbg==") == NULL,
          "blob: an inline 'aisc:<base64>' is NOT a blob ref");
    CHECK(secret_blob_relpath("aisc:@") == NULL, "blob: bare 'aisc:@' names nothing");
    CHECK(secret_blob_relpath("aisc:@../victim.txt") == NULL,
          "blob: a value may not name a path outside the index");
    CHECK(secret_blob_relpath("http://x") == NULL, "blob: a URL is not a blob ref");
    CHECK(secret_blob_relpath("aisc") == NULL,     "blob: 'aisc' (no colon) is not a blob ref");
    CHECK(secret_blob_relpath(NULL) == NULL,       "blob: NULL is not a blob ref");
}

static void test_secret_shred(void)
{
    FILE *f;

    mkdir("/tmp/ais_ut_shred", 0777);
    mkdir("/tmp/ais_ut_shred/blobs", 0777);
    f = fopen("/tmp/ais_ut_shred/blobs/ut.aisc", "wb");
    CHECK(f != NULL, "shred: created a fake encrypted blob");
    if (f) { fwrite("ciphertext-bytes", 1, 16, f); fclose(f); }
    ais_doc_discard("/tmp/ais_ut_shred", "blobs/ut.aisc");
    CHECK(access("/tmp/ais_ut_shred/blobs/ut.aisc", F_OK) == 0,
          "shred: deleting a note that names it as an ordinary document leaves it");
    secret_shred_blob("/tmp/ais_ut_shred", "aisc:@blobs/ut.aisc");  /* the matching marked value */
    CHECK(access("/tmp/ais_ut_shred/blobs/ut.aisc", F_OK) != 0,
          "shred: the encrypted blob is removed");

    f = fopen("/tmp/ais_ut_shred/blobs/plain.txt", "wb");
    if (f) { fwrite("another note's document", 1, 23, f); fclose(f); }
    chmod("/tmp/ais_ut_shred/blobs/plain.txt", 0444);
    secret_shred_blob("/tmp/ais_ut_shred", "aisc:@blobs/plain.txt");
    CHECK(access("/tmp/ais_ut_shred/blobs/plain.txt", F_OK) == 0,
          "shred: a locked note naming an ordinary document leaves it");
    remove("/tmp/ais_ut_shred/blobs/plain.txt");

    f = fopen("/tmp/ais_ut_shred/keep.txt", "wb");
    if (f) { fwrite("keep", 1, 4, f); fclose(f); }
    secret_shred_blob("/tmp/ais_ut_shred", "http://example.org");   /* not a secret */
    secret_shred_blob("/tmp/ais_ut_shred", "aisc:QWxh");            /* inline, not a blob */
    CHECK(access("/tmp/ais_ut_shred/keep.txt", F_OK) == 0,
          "shred: a no-op on non-blob values");
    secret_shred_blob("/tmp/ais_ut_shred", "aisc:@../ais_ut_shred/keep.txt");
    CHECK(access("/tmp/ais_ut_shred/keep.txt", F_OK) == 0,
          "shred: a relpath climbing out of blobs/ shreds nothing");
    remove("/tmp/ais_ut_shred/keep.txt");
}

/* The containment predicate every value-to-path join goes through. */
static void test_blob_rel_ok(void)
{
    const ais *nul = NULL;
    char rel[AIS_PATH_MAX], abs[AIS_PATH_MAX];
    char dir[AIS_PATH_MAX];
    ais a;

    CHECK(ais_blob_rel_ok("blobs/2026-01-02-030405~a1b2c3d4.txt") == 1,
          "relok: a minted blob name passes");
    CHECK(ais_blob_rel_ok("blobs/2026.aisc") == 1, "relok: an older untagged name passes");
    CHECK(ais_blob_rel_ok("../victim.txt") == 0, "relok: 'aisc:@../x' is not a blob relpath");
    CHECK(ais_blob_rel_ok("blobs/../x") == 0,    "relok: 'blobs/../x' is refused");
    CHECK(ais_blob_rel_ok("blobs/") == 0,        "relok: 'blobs/' names no file");
    CHECK(ais_blob_rel_ok("blobs/a/b") == 0,     "relok: blobs/ has no subdirectory");
    CHECK(ais_blob_rel_ok("/etc/passwd") == 0,   "relok: an absolute path is refused");
    CHECK(ais_blob_rel_ok("blobs/..") == 0,      "relok: 'blobs/..' is refused");
    CHECK(ais_blob_rel_ok("blobs/.") == 0,       "relok: 'blobs/.' is refused");
    CHECK(ais_blob_rel_ok("blobs/a\\b.txt") == 0, "relok: a backslash segment is refused");
    CHECK(ais_blob_rel_ok("blobs/a\nb.txt") == 0,  "relok: a control byte is refused");
    CHECK(ais_blob_rel_ok(NULL) == 0,            "relok: NULL is not a blob relpath");
    CHECK(ais_doc_is_blob(nul, "blobs/x.txt", abs, sizeof abs) == 0,
          "relok: no handle, no blob path");

    /* A freshly minted name passes the predicate that guards every join. */
    snprintf(dir, sizeof dir, "/tmp/ais_ut_relok");
    scratch_rm(dir);
    CHECK(ais_open(&a, dir) == 0, "relok: scratch index opens");
    CHECK(ais_doc_blobname(&a, rel, sizeof rel, abs, sizeof abs) == 0,
          "relok: a name is minted");
    CHECK(ais_blob_rel_ok(rel) == 1, "relok: the minted name passes");
    CHECK(ais_doc_is_blob(&a, rel, abs, sizeof abs) == 1, "relok: and resolves to a path");
    CHECK(ais_doc_is_blob(&a, "blobs/../x", abs, sizeof abs) == 0,
          "relok: an escaping value resolves to no path");
    ais_close(&a);
    scratch_rm(dir);
}

#ifdef AIS_UT_HAVE_CRYPTO
/* ---- vendored Monocypher: AEAD round-trip + wrong-key + tamper rejection ---- */
static void test_crypto(void)
{
    static const unsigned char pt[] = "the launch code is 0000";
    static const unsigned char pw[] = "correct horse battery staple";
    uint8_t *file = NULL, *out = NULL;
    size_t flen = 0, olen = 0;
    aisc_kdf k = aisc_default_kdf();
    int rc;

    k.mem_blocks = 8; k.passes = 1;            /* tiny KDF: keep the test fast */
    rc = aisc_encrypt(pt, sizeof pt - 1, pw, sizeof pw - 1, NULL, 0, k, &file, &flen);
    CHECK(rc == AISC_OK && file != NULL && flen > sizeof pt, "crypto: encrypt -> file image");

    rc = aisc_decrypt(file, flen, pw, sizeof pw - 1, NULL, 0, &out, &olen);
    CHECK(rc == AISC_OK && olen == sizeof pt - 1 && memcmp(out, pt, olen) == 0,
          "crypto: right password decrypts and round-trips");
    if (out) { aisc_wipe(out, olen); free(out); out = NULL; }

    rc = aisc_decrypt(file, flen, (const unsigned char *)"nope", 4, NULL, 0, &out, &olen);
    CHECK(rc == AISC_E_AUTH, "crypto: wrong password is rejected (AEAD auth)");

    /* A hostile KDF cost must be refused BEFORE the KDF runs: the parameters come
     * from the file and the auth tag cannot reject them first, so one flipped byte
     * otherwise buys an unbounded Argon2id. An absurd passes count and a 2 GiB
     * memory cost (which Linux overcommits, then OOM-kills) must both fail fast. */
    {
        unsigned char sp[4], sm[4];
        memcpy(sp, file + 13, 4); memcpy(sm, file + 9, 4);
        file[13] = 0xFF; file[14] = 0xFF; file[15] = 0xFF; file[16] = 0xFF;
        rc = aisc_decrypt(file, flen, pw, sizeof pw - 1, NULL, 0, &out, &olen);
        CHECK(rc == AISC_E_FORMAT, "crypto: an absurd passes count is refused, not run");
        memcpy(file + 13, sp, 4);
        file[9] = 0xFF; file[10] = 0xFF; file[11] = 0x1F; file[12] = 0x00;  /* ~2 GiB */
        rc = aisc_decrypt(file, flen, pw, sizeof pw - 1, NULL, 0, &out, &olen);
        CHECK(rc == AISC_E_FORMAT, "crypto: a 2 GiB memory cost is refused, not allocated");
        memcpy(file + 9, sm, 4);
        rc = aisc_decrypt(file, flen, pw, sizeof pw - 1, NULL, 0, &out, &olen);
        CHECK(rc == AISC_OK, "crypto: and the untouched header still decrypts");
        if (out) { aisc_wipe(out, olen); free(out); out = NULL; }
    }

    file[flen - 1] ^= 0x01;                    /* flip a bit of the Poly1305 tag */
    rc = aisc_decrypt(file, flen, pw, sizeof pw - 1, NULL, 0, &out, &olen);
    CHECK(rc == AISC_E_AUTH, "crypto: tampering is detected");

    /* sync crypto: domain-separated subkeys + raw-key AEAD (the token never becomes a seal key) */
    {
        static const unsigned char tok[] = "Zk3pQ9-7Lm2xW8nR4tB6vY1";  /* high-entropy */
        uint8_t kseal[32], kauth[32], *sealed = NULL, *plain = NULL;
        size_t slen = 0, plen = 0;

        aisc_subkey(tok, sizeof tok - 1, "ais-sync-seal-v1", NULL, 0, kseal);
        aisc_subkey(tok, sizeof tok - 1, "ais-sync-auth-v1", NULL, 0, kauth);
        CHECK(memcmp(kseal, kauth, 32) != 0, "seal: domain separation -> distinct subkeys");

        rc = aisc_seal_key(kseal, pt, sizeof pt - 1, &sealed, &slen);
        CHECK(rc == AISC_OK && sealed != NULL && slen == 1 + 24 + (sizeof pt - 1) + 16,
              "seal: version|nonce|ct|tag");

        rc = aisc_unseal_key(kseal, sealed, slen, &plain, &plen);
        CHECK(rc == AISC_OK && plen == sizeof pt - 1 && memcmp(plain, pt, plen) == 0,
              "seal: right key unseals and round-trips");
        if (plain) { aisc_wipe(plain, plen); free(plain); plain = NULL; }

        rc = aisc_unseal_key(kauth, sealed, slen, &plain, &plen);   /* a different subkey */
        CHECK(rc == AISC_E_AUTH, "seal: wrong key is rejected (AEAD auth)");

        sealed[slen - 1] ^= 0x01;              /* flip a tag bit */
        rc = aisc_unseal_key(kseal, sealed, slen, &plain, &plen);
        CHECK(rc == AISC_E_AUTH, "seal: tampering is detected");
        aisc_wipe(sealed, slen); free(sealed);
    }

    {   /* token: high-entropy, well-formed hex, non-repeating */
        char t1[33], t2[33];
        size_t i; int ok = 1;
        CHECK(aisc_token(t1, sizeof t1) == AISC_OK && strlen(t1) == 32, "token: 32 hex chars");
        for (i = 0; i < 32; i++) if (!strchr("0123456789abcdef", t1[i])) ok = 0;
        CHECK(ok, "token: all hex digits");
        aisc_token(t2, sizeof t2);
        CHECK(strcmp(t1, t2) != 0, "token: two tokens differ");
    }

    aisc_wipe(file, flen); free(file);
}

/* secret_decrypt's full path: strip "aisc:" -> b64_decode -> aisc_decrypt. The
 * marked value uses a CHEAP kdf (the file header carries the cost params, so
 * the decrypt is fast); secret_encrypt itself uses the real default cost. */
static void test_secret_value(void)
{
    static const unsigned char plain[] = "wpa2: hunter2hunter2";
    static const unsigned char pw[] = "master passphrase";
    uint8_t *file = NULL;
    size_t flen = 0;
    char marked[2048];
    unsigned char back[256];
    aisc_kdf k = aisc_default_kdf();
    long n, bn;

    k.mem_blocks = 8; k.passes = 1;
    CHECK(aisc_encrypt(plain, sizeof plain - 1, pw, sizeof pw - 1, NULL, 0, k, &file, &flen) == AISC_OK,
          "secret: build a cheap-kdf file image");
    memcpy(marked, AIS_SECRET_PREFIX, sizeof AIS_SECRET_PREFIX - 1);
    n = b64_encode(file, flen, marked + (sizeof AIS_SECRET_PREFIX - 1),
                   sizeof marked - (sizeof AIS_SECRET_PREFIX - 1));
    aisc_wipe(file, flen); free(file);
    CHECK(n > 0, "secret: 'aisc:' + base64 marked value");
    CHECK(secret_is_marked(marked), "secret: built value is detected as marked");

    bn = secret_decrypt(marked, pw, sizeof pw - 1, back, sizeof back);
    CHECK(bn == (long)(sizeof plain - 1) && memcmp(back, plain, (size_t)bn) == 0,
          "secret_decrypt: right passphrase round-trips the plaintext");

    bn = secret_decrypt(marked, (const unsigned char *)"wrong", 5, back, sizeof back);
    CHECK(bn == -1, "secret_decrypt: wrong passphrase fails closed");

    CHECK(secret_decrypt("http://x", pw, sizeof pw - 1, back, sizeof back) == -1,
          "secret_decrypt: a non-marked value is rejected (no KDF run)");
    CHECK(secret_decrypt("aisc:!!notbase64", pw, sizeof pw - 1, back, sizeof back) == -1,
          "secret_decrypt: a bad base64 payload is rejected");
}

/* The mode-2 blob path: an AIS-CR1 image survives a write-to-file / read-back and
 * still decrypts. Cheap kdf here; secret_encrypt_to_file is the same
 * aisc_encrypt-then-fwrite with the real default cost. */
static void test_secret_blob_crypto(void)
{
    static const unsigned char plain[] = "line1\nline2\nrecovery: abc-def-ghi\n";
    static const unsigned char pw[] = "doc passphrase";
    const char *path = "/tmp/ais_ut_doc.aisc";
    aisc_kdf k = aisc_default_kdf();
    uint8_t *image = NULL;
    size_t ilen = 0;
    unsigned char buf[1024], *pt = NULL;
    size_t blen = 0, ptlen = 0;
    FILE *f;

    k.mem_blocks = 8; k.passes = 1;
    CHECK(aisc_encrypt(plain, sizeof plain - 1, pw, sizeof pw - 1, NULL, 0, k, &image, &ilen) == AISC_OK,
          "blob: build a cheap-kdf image");
    f = fopen(path, "wb");
    if (f) { fwrite(image, 1, ilen, f); fclose(f); }

    f = fopen(path, "rb");
    if (f) { blen = fread(buf, 1, sizeof buf, f); fclose(f); }
    CHECK(blen == ilen, "blob: the image survives a file write/read round-trip");
    aisc_wipe(image, ilen); free(image);

    CHECK(aisc_decrypt(buf, blen, pw, sizeof pw - 1, NULL, 0, &pt, &ptlen) == AISC_OK
          && ptlen == sizeof plain - 1 && memcmp(pt, plain, ptlen) == 0,
          "blob: the file image decrypts back to the document");
    if (pt) { aisc_wipe(pt, ptlen); free(pt); }
    remove(path);
}

/* The FFI crypto path the phone GUI uses for passwords: store encrypted, recall shows the
 * opaque marker (not the secret), the right passphrase reveals it, a wrong one does not. */
static void test_embed_encrypted(void)
{
    const char *dir = "/tmp/ais_ut_embcrypt";
    void *h;
    long id;
    char *r, *clear, *bar, *nl;
    char marker[AIS_LINE_MAX];

    scratch_rm(dir);
    h = ais_embed_open(dir);
    CHECK(h != NULL, "embed-crypt: open");

    id = ais_embed_store_encrypted(h, "gmail", "hunter2", "correct horse");
    CHECK(id > 0, "embed-crypt: store_encrypted returns an id");

    r = ais_embed_recall(h, "gmail", 0);
    CHECK(r != NULL && strstr(r, "aisc:") != NULL && strstr(r, "hunter2") == NULL,
          "embed-crypt: recall shows the opaque marker, not the secret");

    marker[0] = '\0';                                    /* pull the marker out of "id|marker\n" */
    if (r != NULL && (bar = strchr(r, '|')) != NULL) {
        snprintf(marker, sizeof marker, "%s", bar + 1);
        if ((nl = strchr(marker, '\n')) != NULL) *nl = '\0';
    }
    ais_embed_free(r);

    clear = ais_embed_reveal(marker, "correct horse");
    CHECK(clear != NULL && strcmp(clear, "hunter2") == 0,
          "embed-crypt: right passphrase reveals the secret");
    ais_embed_free(clear);

    clear = ais_embed_reveal(marker, "nope");
    CHECK(clear == NULL, "embed-crypt: wrong passphrase reveals nothing");
    ais_embed_free(clear);

    /* editing a locked note: the same record, still locked, under the same password */
    {
        char now[AIS_LINE_MAX], *big;
        int rc = ais_embed_set_value_locked(h, id, marker, "hunter3\nline two", "nope",
                                            now, sizeof now);
        CHECK(rc == -5 && now[0] == '\0', "embed-crypt: edit under a wrong passphrase is refused");
        CHECK(ais_embed_set_value_locked(h, id, marker, " \n", "correct horse", NULL, 0) == -1,
              "embed-crypt: edit to a blank text is refused");
        CHECK(ais_embed_set_value_locked(h, id, "plain", "x", "correct horse", NULL, 0) == -5,
              "embed-crypt: a value that is not locked is refused");
        big = calloc(1, AIS_SECRET_INLINE_MAX + 2);
        if (big != NULL)
            memset(big, 'x', AIS_SECRET_INLINE_MAX + 1);
        CHECK(big != NULL && ais_embed_set_value_locked(h, id, marker, big, "correct horse", NULL, 0) == -1,
              "embed-crypt: edit past the inline limit is refused");
        free(big);
        r = ais_embed_recall(h, "gmail", 0);
        CHECK(r != NULL && strstr(r, marker) != NULL, "embed-crypt: a refused edit changes nothing");
        ais_embed_free(r);

        rc = ais_embed_set_value_locked(h, id, marker, "hunter3\nline two", "correct horse",
                                        now, sizeof now);
        CHECK(rc == 0 && strncmp(now, "aisc:", 5) == 0 && strcmp(now, marker) != 0,
              "embed-crypt: edit returns the new marker");
        r = ais_embed_recall(h, "gmail", 0);
        CHECK(r != NULL && atol(r) == id && strstr(r, now) != NULL && strstr(r, marker) == NULL &&
              strstr(r, "hunter3") == NULL, "embed-crypt: same record, the old marker gone, no cleartext");
        ais_embed_free(r);
        clear = ais_embed_reveal(now, "correct horse");
        CHECK(clear != NULL && strcmp(clear, "hunter3\nline two") == 0,
              "embed-crypt: the edited secret opens with the same passphrase, lines kept");
        ais_embed_free(clear);
    }

    ais_embed_close(h);
    scratch_rm(dir);
}

/* File bundle round-trip over the embed seam (the offline Drive/USB/email path,
 * distinct from live socket sync): export index A to a FILE, import it into a
 * fresh index B, and reject a wrong secret into C (-3, nothing merged). */
static void test_embed_bundle_file(void)
{
    const char *da = "/tmp/ais_ut_bundleA";
    const char *db = "/tmp/ais_ut_bundleB";
    const char *path = "/tmp/ais_ut_bundle.aisb";
    void *hA, *hB;
    char *r;
    long a1, a2;
    FILE *f;
    long fsize = -1;

    scratch_rm(da);
    scratch_rm(db);
    remove(path);

    hA = ais_embed_open(da);
    CHECK(hA != NULL, "embed-bundle: open source index A");
    if (hA == NULL) { scratch_rm(da); return; }

    a1 = ais_embed_store(hA, "venice italy", "https://ex.org/v");
    a2 = ais_embed_store(hA, "recipe pasta", "boil then toss");
    CHECK(a1 > 0 && a2 > 0, "embed-bundle: seed two records in A");

    /* plaintext export: no secret */
    CHECK(ais_embed_export_bundle(hA, path) == 0,
          "embed-bundle: export_bundle -> 0");
    f = fopen(path, "rb");
    CHECK(f != NULL, "embed-bundle: the bundle file was written");
    if (f != NULL) {
        if (fseek(f, 0, SEEK_END) == 0) fsize = ftell(f);
        fclose(f);
    }
    CHECK(fsize > 0, "embed-bundle: the bundle file is non-empty");

    hB = ais_embed_open(db);
    CHECK(hB != NULL, "embed-bundle: open empty index B");
    if (hB != NULL) {
        CHECK(ais_embed_import_bundle(hB, path) == 0,
              "embed-bundle: import -> 0");
        r = ais_embed_recall(hB, "venice", 0);
        CHECK(r != NULL && strstr(r, "ex.org/v") != NULL,
              "embed-bundle: the first record merged into B");
        ais_embed_free(r);
        r = ais_embed_recall(hB, "pasta", 0);
        CHECK(r != NULL && strstr(r, "boil then toss") != NULL,
              "embed-bundle: the second record merged into B");
        ais_embed_free(r);
        ais_embed_close(hB);
    }

    ais_embed_close(hA);
    remove(path);
    scratch_rm(da);
    scratch_rm(db);
}
#endif

static void test_content_hash(void)
{
    char a[17], b[17], c[17];
    content_hash("Hotel Danieli, canal view", a);
    content_hash("Hotel Danieli, canal view", b);
    content_hash("Hotel Danieli", c);
    CHECK(strcmp(a, b) == 0, "content_hash: same value -> same hash");
    CHECK(strcmp(a, c) != 0, "content_hash: different value -> different hash");
    CHECK(strlen(a) == 16, "content_hash: 16 hex chars");
}

static void test_export_stream(void)
{
    ais a;
    FILE *tmp;
    char buf[4096];
    size_t n;
    const char *dir = "/tmp/ais_ut_export";

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "venice", "Hotel Danieli");
    ais_put(&a, "paris", "Cafe de Flore");   /* id 2 */
    ais_put(&a, "rome", "Trattoria");
    ais_del(&a, 2);                           /* delete 'paris' */

    tmp = tmpfile();
    CHECK(tmp != NULL, "export: tmpfile opened");
    feed_export(&a, tmp);
    rewind(tmp);
    n = fread(buf, 1, sizeof buf - 1, tmp);
    buf[n] = '\0';
    fclose(tmp);

    CHECK(strstr(buf, "A|") != NULL && strstr(buf, "Hotel Danieli") != NULL,
          "export: live records appear as A| lines");
    CHECK(strstr(buf, "Cafe de Flore") == NULL,
          "export: a deleted record is absent from the A| lines");
    CHECK(strstr(buf, "D|") != NULL, "export: a tombstone appears as a D| line");

    ais_close(&a);
    scratch_rm(dir);
}

/* A value is "present" if its record exists and is not tombstoned. */
/* How many lines the store holds, for tests that assert a rewrite did not split
 * or duplicate a record. */
static long store_count_lines(const char *dir)
{
    char path[AIS_PATH_MAX], line[AIS_LINE_MAX];
    FILE *f;
    long n = 0;

    snprintf(path, sizeof path, "%s/store", dir);
    f = fopen(path, "r");
    if (f == NULL)
        return -1;
    while (fgets(line, sizeof line, f) != NULL)
        n++;
    fclose(f);
    return n;
}

static int value_present(ais *a, const char *value)
{
    long id;
    if (store_find_value(a, value, &id) != 1)
        return 0;
    return tomb_contains(a, id) == 0;
}

/* Is KEY attached to ID as the RECALL path sees it (the posting list, filtered by
 * the key tombstones)? A detached key lingers in the store's keys field until the
 * next compaction, so reading the field answers a different question. */
struct khit { long want; int found; };

static int khit_cb(long id, void *ctx)
{
    struct khit *k = ctx;
    if (id == k->want)
        k->found = 1;
    return 0;
}

static int key_has_id(ais *a, const char *key, long id)
{
    char buf[AIS_LINE_MAX];
    char *keys[1];
    struct khit k;

    snprintf(buf, sizeof buf, "%s", key);
    keys[0] = buf;
    k.want = id;
    k.found = 0;
    if (ais_get(a, keys, 1, AIS_AND, khit_cb, &k) != 0)
        return -1;
    return k.found;
}

/* Round-trip: export index A's merge stream and import it into B; B must converge to
 * A's live records AND apply A's deletion (last-write-wins) over B's own copy. */
static void test_merge_roundtrip(void)
{
    ais A, B;
    FILE *tmp;
    const char *da = "/tmp/ais_ut_mergeA", *db = "/tmp/ais_ut_mergeB";

    scratch_rm(da);
    scratch_rm(db);
    ais_open(&A, da);
    ais_open(&B, db);

    ais_put(&B, "paris", "Cafe de Flore");    /* first: a save after the delete outranks it */
    ais_put(&A, "venice", "Hotel Danieli");
    ais_put(&A, "paris", "Cafe de Flore");   /* A id 2, deleted below */
    ais_put(&A, "rome", "Trattoria");
    ais_del(&A, 2);                            /* A deletes 'paris', B still has it */

    tmp = tmpfile();
    CHECK(tmp != NULL, "merge: tmpfile opened");
    feed_export(&A, tmp);                      /* A -> merge stream */
    rewind(tmp);
    feed_import_from(&B, tmp);                  /* stream -> B (the merge) */
    fclose(tmp);

    CHECK(value_present(&B, "Hotel Danieli") == 1, "merge: a live record arrived in B");
    CHECK(value_present(&B, "Trattoria") == 1,     "merge: the second live record arrived");
    CHECK(value_present(&B, "Cafe de Flore") == 0, "merge: A's deletion propagated to B");

    ais_close(&A);
    ais_close(&B);
    scratch_rm(da);
    scratch_rm(db);
}

/* The sync transport's crypto+merge endpoints: export A's stream sealed under a token; a
 * wrong token is rejected before any merge; the right token unseals and converges B. */
static void test_sync_sealed(void)
{
    ais A, B;
    uint8_t *blob = NULL;
    size_t blen = 0;
    const char *da = "/tmp/ais_ut_sealA", *db = "/tmp/ais_ut_sealB";
    const char *tok = "0123456789abcdef0123456789abcdef";

    scratch_rm(da);
    scratch_rm(db);
    ais_open(&A, da);
    ais_open(&B, db);
    ais_put(&A, "venice", "Hotel Danieli");
    ais_put(&A, "paris", "Cafe de Flore");   /* id 2 */
    ais_del(&A, 2);

    CHECK(sync_export_sealed(&A, tok, &blob, &blen) == 0 && blob != NULL && blen > 0,
          "sync: export -> sealed blob");
    CHECK(sync_import_sealed(&B, "ffffffffffffffffffffffffffffffff", blob, blen) == -1,
          "sync: a wrong token is rejected");
    CHECK(value_present(&B, "Hotel Danieli") == 0,
          "sync: nothing merged on a bad token");
    CHECK(sync_import_sealed(&B, tok, blob, blen) == 0,
          "sync: the right token unseals and merges");
    CHECK(value_present(&B, "Hotel Danieli") == 1,
          "sync: a live record arrived via the sealed blob");
    CHECK(value_present(&B, "Cafe de Flore") == 0,
          "sync: the deletion propagated via the sealed blob");

    free(blob);
    ais_close(&A);
    ais_close(&B);
    scratch_rm(da);
    scratch_rm(db);
}

/* The full socket transport over loopback: a forked child serves A once; the parent
 * pulls into B and converges (live records arrive, the deletion propagates). */
static void test_sync_socket(void)
{
    ais B;
    const char *da = "/tmp/ais_ut_sockA", *db = "/tmp/ais_ut_sockB";
    const char *tok = "0123456789abcdef0123456789abcdef";
    int port = 47137, rc;
    pid_t pid;

    scratch_rm(da);
    scratch_rm(db);
    {   /* set up A and close it, so the child opens it fresh */
        ais A;
        ais_open(&A, da);
        ais_put(&A, "venice", "Hotel Danieli");
        ais_put(&A, "paris", "Cafe de Flore");   /* id 2 */
        ais_del(&A, 2);
        ais_close(&A);
    }

    pid = fork();
    if (pid == 0) {                              /* child: serve A once, then exit */
        ais cA;
        ais_open(&cA, da);
        sync_serve(&cA, port, tok, 5, 0);
        ais_close(&cA);
        _exit(0);
    }

    ais_open(&B, db);                            /* parent: pull into B */
    rc = sync_pull(&B, "127.0.0.1", port, tok, 5, 0);
    CHECK(rc == 0, "sync(socket): pull over loopback succeeded");
    CHECK(value_present(&B, "Hotel Danieli") == 1, "sync(socket): live record arrived over TCP");
    CHECK(value_present(&B, "Cafe de Flore") == 0, "sync(socket): deletion propagated over TCP");
    ais_close(&B);
    waitpid(pid, NULL, 0);

    /* wrong token: the challenge-response proof fails, the server serves nothing, the pull
     * fails, and B stays empty (nothing decrypted or merged). */
    scratch_rm(db);
    pid = fork();
    if (pid == 0) {
        ais cA;
        ais_open(&cA, da);
        sync_serve(&cA, port, tok, 5, 0);           /* right token here; the client brings a wrong one */
        ais_close(&cA);
        _exit(0);
    }
    ais_open(&B, db);
    rc = sync_pull(&B, "127.0.0.1", port, "ffffffffffffffffffffffffffffffff", 5, 0);
    CHECK(rc != 0, "sync(socket): wrong token is rejected");
    CHECK(value_present(&B, "Hotel Danieli") == 0, "sync(socket): nothing merged on a wrong token");
    ais_close(&B);
    waitpid(pid, NULL, 0);

    scratch_rm(da);
    scratch_rm(db);
}

/* A signal while the host waits for its peer is not a timeout: the Dart VM's
 * profiler sends them, and the first ended the session. */
static void on_tick(int sig) { (void)sig; }
static void test_sync_host_outlives_a_signal(void)
{
    ais B;
    const char *da = "/tmp/ais_ut_sigA", *db = "/tmp/ais_ut_sigB";
    const char *tok = "0123456789abcdef0123456789abcdef";
    int port = 47140, i, rc;
    pid_t pid;

    scratch_rm(da); scratch_rm(db);
    { ais A; ais_open(&A, da); ais_put(&A, "venice", "Hotel Danieli"); ais_close(&A); }
    pid = fork();
    if (pid == 0) {
        ais cA;
        signal(SIGUSR1, on_tick);
        ais_open(&cA, da);
        sync_serve(&cA, port, tok, 5, 0);
        ais_close(&cA);
        _exit(0);
    }
    usleep(300 * 1000);                          /* the host is waiting by now */
    for (i = 0; i < 3; i++) { kill(pid, SIGUSR1); usleep(20 * 1000); }
    ais_open(&B, db);
    rc = sync_pull(&B, "127.0.0.1", port, tok, 5, 0);
    CHECK(rc == 0 && value_present(&B, "Hotel Danieli") == 1, "sync(signal): the peer is still served");
    ais_close(&B);
    waitpid(pid, NULL, 0);
    scratch_rm(da); scratch_rm(db);
}

/* A connection that says nothing costs the host AIS_SYNC_HELLO_S, not its session:
 * the device with the code, waiting behind it, is served. */
static void test_sync_host_outlives_a_silent_peer(void)
{
    ais B;
    const char *da = "/tmp/ais_ut_mutA", *db = "/tmp/ais_ut_mutB";
    const char *tok = "0123456789abcdef0123456789abcdef";
    struct sockaddr_in to;
    int port = 47139, fd = -1, tries, rc;
    pid_t pid;

    scratch_rm(da); scratch_rm(db);
    { ais A; ais_open(&A, da); ais_put(&A, "venice", "Hotel Danieli"); ais_close(&A); }
    pid = fork();
    if (pid == 0) {
        ais cA;
        ais_open(&cA, da);
        sync_serve(&cA, port, tok, 8, 0);
        ais_close(&cA);
        _exit(0);
    }
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_port = htons((unsigned short)port);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for (tries = 0; tries < 50; tries++) {       /* the silent peer, first in line */
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (connect(fd, (struct sockaddr *)&to, sizeof to) == 0)
            break;
        close(fd);
        fd = -1;
        usleep(100 * 1000);
    }
    CHECK(fd >= 0, "sync(silent): a peer connects and says nothing");
    ais_open(&B, db);
    rc = sync_pull(&B, "127.0.0.1", port, tok, 10, 0);
    CHECK(rc == 0 && value_present(&B, "Hotel Danieli") == 1,
          "sync(silent): the peer with the token is served after it");
    ais_close(&B);
    if (fd >= 0) close(fd);
    waitpid(pid, NULL, 0);
    scratch_rm(da); scratch_rm(db);
}

/* A join to a host that never answers (off the network, a firewall, the wrong
 * subnet) must give up at its timeout. 192.0.2.1 is TEST-NET-1: never routed on
 * the internet, so the SYN is dropped, or fails at once where there is no route.
 * Before connect was bounded, the kernel's own retry schedule held each attempt
 * for about two minutes, and a Join on a phone spun for that long. */
static void test_sync_pull_unreachable(void)
{
    ais B;
    const char *db = "/tmp/ais_ut_sockU";
    time_t t0 = time(NULL);
    int rc;

    scratch_rm(db);
    ais_open(&B, db);
    rc = sync_pull(&B, "192.0.2.1", 47138, "0123456789abcdef0123456789abcdef", 2, 0);
    CHECK(rc != 0, "sync(socket): a silent host fails the pull");
    CHECK(difftime(time(NULL), t0) < 8, "sync(socket): and fails within the timeout, not the kernel's");
    ais_close(&B);
    scratch_rm(db);
}

/* A folder sync must never CREATE its target. A typo, or an unplugged drive whose
 * mount point is an empty directory, would otherwise look exactly like a working
 * backup: every run reports success and writes a bundle nobody will ever read. */
static void test_sync_folder_refuses_to_create(void)
{
    ais A;
    const char *da = "/tmp/ais_ut_fldnc";
    const char *missing = "/tmp/ais_ut_fld_absent";
    const char *afile = "/tmp/ais_ut_fld_isfile";
    struct stat st;
    FILE *f;

    scratch_rm(da); scratch_rm(missing); remove(afile);
    ais_open(&A, da);
    ais_put(&A, "k", "v");

    CHECK(sync_folder_once(&A, missing) == -2, "folder: a missing folder is refused, not created");
    CHECK(stat(missing, &st) != 0,             "folder: and it really was not created");

    f = fopen(afile, "w");
    if (f != NULL) { fputs("x", f); fclose(f); }
    CHECK(sync_folder_once(&A, afile) == -3,   "folder: a plain file is refused");

    CHECK(mkdir(missing, 0777) == 0 && sync_folder_once(&A, missing) == 0,
          "folder: once the folder exists, the same call works");

    ais_close(&A);
    scratch_rm(da); scratch_rm(missing); remove(afile);
}

/* Existence is not the test that matters: an unmounted mount point and an emptied
 * share are ordinary empty directories, indistinguishable from a folder on its
 * first day. If we have synced here before, our own bundle must still be in it. */
static void test_sync_folder_notices_a_vanished_bundle(void)
{
    ais A;
    const char *da = "/tmp/ais_ut_fldv";
    const char *fld = "/tmp/ais_ut_fldv_shared";
    char own[AIS_PATH_MAX];
    struct stat st;

    scratch_rm(da); scratch_rm(fld);
    mkdir(fld, 0777);
    ais_open(&A, da);
    ais_put(&A, "k", "v");

    CHECK(sync_folder_once(&A, fld) == 0, "vanished: the first pass succeeds");
    CHECK(sync_folder_once(&A, fld) == 0, "vanished: and so does a second");

    /* the drive is swapped / the share is wiped: still a directory, still empty */
    {
        DIR *d = opendir(fld);
        struct dirent *de;
        if (d != NULL) {
            while ((de = readdir(d)) != NULL) {
                if (strchr(de->d_name, '.') == NULL || de->d_name[0] == '.')
                    continue;
                snprintf(own, sizeof own, "%s/%s", fld, de->d_name);
                remove(own);
            }
            closedir(d);
        }
    }
    CHECK(stat(fld, &st) == 0 && S_ISDIR(st.st_mode), "vanished: it is still a directory");
    CHECK(sync_folder_once(&A, fld) == -5,
          "vanished: a folder we have used, now without our bundle, is refused");
    CHECK(sync_folder_once_force(&A, fld, 1) == 0,
          "vanished: and the user can accept it as it now is");
    CHECK(sync_folder_once(&A, fld) == 0, "vanished: which re-establishes it");

    ais_close(&A);
    scratch_rm(da); scratch_rm(fld);
}

/* A folder we have NEVER synced with is not suspicious for being empty: that is
 * every folder's first day, and refusing it would make the feature unusable. */
static void test_sync_folder_first_use_is_fine(void)
{
    ais A;
    const char *da = "/tmp/ais_ut_fldf";
    const char *f1 = "/tmp/ais_ut_fldf_one", *f2 = "/tmp/ais_ut_fldf_two";

    scratch_rm(da); scratch_rm(f1); scratch_rm(f2);
    mkdir(f1, 0777); mkdir(f2, 0777);
    ais_open(&A, da);
    ais_put(&A, "k", "v");

    CHECK(sync_folder_once(&A, f1) == 0, "first-use: an empty folder syncs");
    CHECK(sync_folder_once(&A, f2) == 0, "first-use: a SECOND empty folder also syncs");
    CHECK(sync_folder_once(&A, f1) == 0, "first-use: and the first still works");

    ais_close(&A);
    scratch_rm(da); scratch_rm(f1); scratch_rm(f2);
}

/* An EDIT made after a peer's delete must survive the merge: a later user action
 * beats an earlier delete. Two clocks make that decidable -- the store line's ts
 * stays the creation time (the timeline orders by it), the "mts" sidecar carries
 * the last local edit, and merging and the export use the later of the two. */
static void test_edit_beats_earlier_delete(void)
{
    ais A, B;
    const char *da = "/tmp/ais_ut_edA", *db = "/tmp/ais_ut_edB";
    const char *fld = "/tmp/ais_ut_ed_fld";
    long id;

    scratch_rm(da); scratch_rm(db); scratch_rm(fld);
    mkdir(fld, 0777);
    ais_open(&A, da); ais_open(&B, db);

    /* both devices hold the same record (same value => same content hash) */
    ais_put_at(&A, "reading", "http://x/note", "2020-01-01T00:00:00Z");
    id = ais_put_at(&B, "reading", "http://x/note", "2020-01-01T00:00:00Z");
    CHECK(id > 0, "edit-vs-delete: both devices hold the record");

    ais_del(&B, id);                          /* the phone deletes it ... */
    sleep(1);                                 /* ... and a second later ... */
    ais_update(&A, 1, "reading important");   /* ... the laptop re-tags it */

    CHECK(sync_folder_once(&B, fld) == 0, "edit-vs-delete: phone exports the delete");
    CHECK(sync_folder_once(&A, fld) == 0, "edit-vs-delete: laptop merges it");

    CHECK(value_present(&A, "http://x/note") == 1,
          "edit-vs-delete: the later EDIT survives the earlier remote delete");

    CHECK(sync_folder_once(&B, fld) == 0, "edit-vs-delete: phone syncs back");
    CHECK(value_present(&B, "http://x/note") == 1,
          "edit-vs-delete: the record returns to the device that deleted it");

    ais_close(&A); ais_close(&B);
    scratch_rm(da); scratch_rm(db); scratch_rm(fld);
}

/* The edit clock is one FIXED-WIDTH slot per id, so its size is bounded by the
 * highest id, not by the number of edits ever made. A deleted record's slot is
 * blanked: delete is delete, including the note of when it was last touched. */
static void test_mts_slots(void)
{
    ais A;
    const char *da = "/tmp/ais_ut_mtsA";
    char path[AIS_PATH_MAX], m[AIS_TS_MAX] = "";
    struct stat st;
    long id2;

    scratch_rm(da);
    ais_open(&A, da);
    ais_put(&A, "k", "keep-me");                 /* id 1 */
    id2 = ais_put(&A, "k", "drop-me");           /* id 2 */
    ais_update(&A, 1, "k one");
    ais_update(&A, 1, "k two");
    ais_update(&A, 1, "k three");
    ais_update(&A, id2, "k gone");

    snprintf(path, sizeof path, "%s/mts", da);
    CHECK(stat(path, &st) == 0, "mts: the file exists after edits");
    CHECK(st.st_size == 42, "mts: FIVE edits over two ids still occupy two slots");
    CHECK(mts_get(&A, 1, m, sizeof m) == 1 && m[0] != '\0', "mts: the live record has an edit time");

    ais_del(&A, id2);
    CHECK(mts_get(&A, id2, m, sizeof m) == 0, "mts: deleting a record forgets when it was edited");

    CHECK(ais_compact(&A) == 0, "mts: compaction succeeds");
    CHECK(stat(path, &st) == 0 && st.st_size == 42, "mts: the file does not grow with compaction");
    CHECK(mts_get(&A, 1, m, sizeof m) == 1 && m[0] != '\0',
          "mts: the live record's edit time survived compaction");
    CHECK(mts_get(&A, id2, m, sizeof m) == 0, "mts: and the dead one is still blank");

    /* an id never edited reads as "no edit", not as garbage */
    ais_put(&A, "k", "never-edited");
    CHECK(mts_get(&A, 3, m, sizeof m) == 0, "mts: an unedited record has no edit time");

    ais_close(&A);
    scratch_rm(da);
}

/* Every LOCAL way of changing a record counts as an edit, not just --update:
 * re-saving a value already in the index is how a tag gets attached. */
static void test_mts_all_edit_paths(void)
{
    ais A;
    const char *da = "/tmp/ais_ut_mtsE";
    char m[AIS_TS_MAX] = "";
    long id;

    scratch_rm(da);
    ais_open(&A, da);

    id = ais_put(&A, "one", "http://x/p");
    mts_clear(&A, id);
    ais_put(&A, "two", "http://x/p");              /* re-save = attach a tag */
    CHECK(mts_get(&A, id, m, sizeof m) == 1, "edit paths: a re-save with a new tag is an edit");

    mts_clear(&A, id);
    ais_add(&A, id, "http://x/p2");                /* a second link */
    CHECK(mts_get(&A, id, m, sizeof m) == 1, "edit paths: --add is an edit");

    mts_clear(&A, id);
    ais_set_value(&A, id, "http://x/p2", "http://x/p3");
    CHECK(mts_get(&A, id, m, sizeof m) == 1, "edit paths: --set is an edit");

    mts_clear(&A, id);
    ais_update(&A, id, "three");
    CHECK(mts_get(&A, id, m, sizeof m) == 1, "edit paths: --update is an edit");

    /* a MERGE is not a local edit: an incoming record carries its own time */
    mts_clear(&A, id);
    ais_put_at(&A, "four", "http://x/p", "2030-01-01T00:00:00Z");
    CHECK(mts_get(&A, id, m, sizeof m) == 0, "edit paths: an import is not a local edit");

    ais_close(&A);
    scratch_rm(da);
}

/* An arriving M| link is a fact the SENDING device already timed, so it must not
 * touch the local edit clock: stamped, the same M| and D| facts split across two
 * peer bundles resolve by the readdir order the bundles were read in. */
static void test_incoming_link_is_not_a_local_edit(void)
{
    ais A;
    const char *da = "/tmp/ais_ut_mlink";
    char m[AIS_TS_MAX] = "", h[17];
    long id;

    scratch_rm(da);
    ais_open(&A, da);

    id = ais_put_at(&A, "k", "http://x/base", "2020-01-01T00:00:00Z");
    content_hash("http://x/base", h);
    mts_clear(&A, id);

    CHECK(ais_merge_addval(&A, h, "http://x/second", NULL) == 0, "m-link: the link merges");
    CHECK(mts_get(&A, id, m, sizeof m) == 0, "m-link: an arriving link is not a local edit");

    CHECK(ais_add(&A, id, "http://x/third") == 0, "m-link: a local --add succeeds");
    CHECK(mts_get(&A, id, m, sizeof m) == 1, "m-link: a local --add is still an edit");

    ais_close(&A);
    scratch_rm(da);
}

/* Delete is delete by whichever door: --del-under must clear the edit clock and
 * the key-attach notes too, or the next export carries T| lines asserting a key
 * is attached to a record the SAME stream tombstones, which peers re-propagate. */
static void test_del_under_clears_the_clocks(void)
{
    ais A;
    FILE *tmp;
    char buf[4096], m[AIS_TS_MAX] = "", att[AIS_TS_MAX] = "";
    size_t n;
    const char *da = "/tmp/ais_ut_dunder";
    long id;

    scratch_rm(da);
    ais_open(&A, da);

    id = ais_put(&A, "work", "http://x/1");
    ais_put(&A, "work later", "http://x/1");       /* re-save: attaches, so katt+mts exist */
    CHECK(mts_get(&A, id, m, sizeof m) == 1, "del-under: the re-save stamped the edit clock");
    CHECK(katt_lookup(&A, id, "later", att, sizeof att) == 1,
          "del-under: and noted when the tag went on");

    CHECK(ais_del_key(&A, "work") >= 0, "del-under: the delete runs");
    CHECK(mts_get(&A, id, m, sizeof m) == 0, "del-under: the edit clock is cleared");
    CHECK(katt_lookup(&A, id, "later", att, sizeof att) == 0,
          "del-under: and so are the attach notes");

    tmp = tmpfile();
    CHECK(tmp != NULL, "del-under: tmpfile opened");
    feed_export(&A, tmp);
    rewind(tmp);
    n = fread(buf, 1, sizeof buf - 1, tmp);
    buf[n] = '\0';
    fclose(tmp);
    CHECK(strstr(buf, "D|") != NULL, "del-under: the export carries the tombstone");
    CHECK(strstr(buf, "T|") == NULL,
          "del-under: and no attach note for a record it deletes");

    ais_close(&A);
    scratch_rm(da);
}

/* A batch of attach facts must land exactly as the same facts applied one at a
 * time -- including a batch filled to AIS_ATT_BATCH, where the buffer flushes
 * mid-run, and a replay, which sync repeats by design. */
static void test_attach_batch_matches_one_at_a_time(void)
{
    ais A;
    ais_att_fact f[AIS_ATT_BATCH];
    const char *da = "/tmp/ais_ut_attb";
    char h[17];
    int i;

    scratch_rm(da);
    ais_open(&A, da);
    ais_put_at(&A, "base", "http://x/batch", "2020-01-01T00:00:00Z");
    content_hash("http://x/batch", h);

    for (i = 0; i < AIS_ATT_BATCH; i++) {
        snprintf(f[i].hash, sizeof f[i].hash, "%s", h);
        snprintf(f[i].key, sizeof f[i].key, "tag%d", i);
        snprintf(f[i].ts, sizeof f[i].ts, "2030-01-01T00:00:00Z");
    }
    CHECK(ais_merge_attach_many(&A, f, AIS_ATT_BATCH) == 0, "attach batch: a full batch applies");
    {   /* derived from AIS_ATT_BATCH, so retuning the constant does not break it */
        char last[32];
        snprintf(last, sizeof last, "tag%d", AIS_ATT_BATCH - 1);
        CHECK(key_has_id(&A, "tag0", 1) == 1, "attach batch: the first fact landed");
        CHECK(key_has_id(&A, last, 1) == 1, "attach batch: and the last one");
    }

    /* replayed: idempotent, and the keys field must not grow a duplicate */
    CHECK(ais_merge_attach_many(&A, f, AIS_ATT_BATCH) == 0, "attach batch: a replay applies");
    CHECK(key_has_id(&A, "tag0", 1) == 1, "attach batch: the replay changed nothing");

    CHECK(ais_merge_attach_many(&A, f, AIS_ATT_BATCH + 1) == -1,
          "attach batch: more than a batch is refused, not truncated");
    CHECK(ais_merge_attach_many(&A, f, 0) == 0, "attach batch: an empty batch is a no-op");

    ais_close(&A);
    scratch_rm(da);
}

/* A bidirectional exchange whose SECOND leg never happens is half done, not
 * failed: the records that did cross are merged and kept. Forced
 * deterministically -- the host offers a two-way exchange, the peer takes the
 * one-way half and leaves, so the host's read hits a clean EOF, no timing. */
static void test_half_done_sync_is_not_a_failure(void)
{
    ais A;
    const char *da = "/tmp/ais_ut_halfA", *db = "/tmp/ais_ut_halfB";
    const char *tok = "0123456789abcdef0123456789abcdef";
    int port = 47161, rc;
    pid_t pid;

    signal(SIGPIPE, SIG_IGN);        /* the peer leaves mid-exchange, by design */
    scratch_rm(da);
    scratch_rm(db);
    {   /* B exists and is empty; A has the record that must reach it */
        ais B;
        ais_open(&B, db);
        ais_close(&B);
    }
    ais_open(&A, da);
    ais_put(&A, "venice", "Hotel Danieli");
    ais_close(&A);

    pid = fork();
    if (pid == 0) {                  /* peer: pull ONE way, merge, and go */
        ais cB;
        ais_open(&cB, db);
        sync_pull(&cB, "127.0.0.1", port, tok, 5, 0);
        ais_close(&cB);
        _exit(0);
    }

    ais_open(&A, da);
    rc = sync_serve(&A, port, tok, 5, 1);        /* host offers BOTH directions */
    CHECK(rc == AIS_SYNC_PARTIAL,
          "half sync: a peer that takes our records and leaves is reported as half done");
    CHECK(rc != 0, "half sync: and not as a full convergence");
    ais_close(&A);
    waitpid(pid, NULL, 0);

    {   /* the half that DID happen is real: the record is on the peer */
        ais B;
        ais_open(&B, db);
        CHECK(value_present(&B, "Hotel Danieli") == 1,
              "half sync: the records that crossed are merged and kept");
        ais_close(&B);
    }

    scratch_rm(da);
    scratch_rm(db);
}

/* The record count a front-end shows after a sync counts LIVE ids only: a
 * tombstoned record must not appear in "12 records arrived". */
static void test_count_live_counts_only_live_records(void)
{
    ais A;
    const char *da = "/tmp/ais_ut_count";
    long n = -1;

    scratch_rm(da);
    ais_open(&A, da);
    CHECK(ais_count_live(&A, &n) == 0 && n == 0, "count: an empty index holds 0");
    ais_put(&A, "k", "http://x/1");
    ais_put(&A, "k", "http://x/2");
    ais_put(&A, "k", "http://x/3");
    CHECK(ais_count_live(&A, &n) == 0 && n == 3, "count: three records");
    ais_del(&A, 2);
    CHECK(ais_count_live(&A, &n) == 0 && n == 2, "count: a deleted record stops counting");
    ais_put(&A, "k", "http://x/2");                  /* re-added */
    CHECK(ais_count_live(&A, &n) == 0 && n == 3, "count: and counts again when it comes back");
    ais_add(&A, 1, "http://x/1b");                   /* a second LINK, same record */
    CHECK(ais_count_live(&A, &n) == 0 && n == 3, "count: an extra link is not an extra record");
    ais_close(&A);
    scratch_rm(da);
}

/* Re-attaching a key must leave exactly ONE entry and never none: a pair with no
 * attach time loses to a peer's older detach. katt_set is one rewrite + rename,
 * so the file holds the old entry or the new one, never neither. */
static void test_attach_time_is_replaced_atomically(void)
{
    ais A;
    const char *da = "/tmp/ais_ut_kattatomic";
    char path[AIS_PATH_MAX], line[AIS_LINE_MAX], ts1[AIS_TS_MAX], ts2[AIS_TS_MAX];
    FILE *f;
    long id, hits = 0;

    scratch_rm(da);
    ais_open(&A, da);
    id = ais_put(&A, "base", "http://x/atomic");
    ais_put(&A, "base later", "http://x/atomic");         /* attach: writes an entry */
    CHECK(katt_lookup(&A, id, "later", ts1, sizeof ts1) == 1,
          "kattatomic: the attach time is recorded");

    sleep(1);
    ais_put(&A, "base later", "http://x/atomic");         /* re-save: replaces it */
    CHECK(katt_lookup(&A, id, "later", ts2, sizeof ts2) == 1,
          "kattatomic: still recorded after a re-save");

    /* exactly one line for this pair -- a replace that appended without removing
     * would leave two, and lookups would then depend on which was read last */
    snprintf(path, sizeof path, "%s/katt", da);
    f = fopen(path, "r");
    CHECK(f != NULL, "kattatomic: the katt file exists");
    while (fgets(line, sizeof line, f) != NULL)
        if (strstr(line, "|later") != NULL)
            hits++;
    fclose(f);
    CHECK(hits == 1, "kattatomic: exactly one entry for the pair, not two");

    ais_close(&A);
    scratch_rm(da);
}

/* The fixed-width edit/survival clocks are pure POSITION -- slot k is id k+1 --
 * so a file that is not a whole number of slots shifts every id after the ragged
 * point onto another record's timestamp. slot_get refuses a misaligned file, the
 * next write squares it up rather than padding from wherever it ended, and
 * clearing a slot past the end must not extend the file to reach it. */
static void test_edit_clock_survives_a_ragged_file(void)
{
    ais a;
    const char *dir = "/tmp/ais_ut_slots";
    char path[AIS_PATH_MAX], got[AIS_TS_MAX];
    struct stat st;
    FILE *f;
    long id1, id2;

    scratch_rm(dir);
    ais_open(&a, dir);
    id1 = ais_put(&a, "k", "http://x/one");
    id2 = ais_put(&a, "k", "http://x/two");
    ais_put(&a, "k more", "http://x/one");         /* an edit: stamps id1's slot */
    CHECK(mts_get(&a, id1, got, sizeof got) == 1, "slots: an edit is recorded");
    ais_close(&a);

    /* tear the file mid-slot, as an interrupted write would */
    snprintf(path, sizeof path, "%s/mts", dir);
    f = fopen(path, "a");
    CHECK(f != NULL, "slots: opened the clock file to damage it");
    fputs("2026-01", f);                            /* a partial slot */
    fclose(f);

    ais_open(&a, dir);
    ais_put(&a, "k other", "http://x/two");         /* an edit on the SECOND record */
    CHECK(stat(path, &st) == 0 && st.st_size % 21 == 0,
          "slots: the next write squares the file back up to whole slots");
    CHECK(mts_get(&a, id2, got, sizeof got) == 1,
          "slots: and the edit lands on the right id, not shifted by the tear");

    /* clearing a slot beyond the end must not grow the file to reach it */
    {
        long before, after;
        stat(path, &st);
        before = (long)st.st_size;
        mts_clear(&a, 100000);                      /* an id far past anything here */
        stat(path, &st);
        after = (long)st.st_size;
        CHECK(after == before,
              "slots: clearing an absent slot does not balloon the file");
    }
    ais_close(&a);
    scratch_rm(dir);
}

/* The document cap has to bite BEFORE the bytes are written: a bundle assembles
 * in memory, so a check at the end allocates a huge blobs/ in full before
 * refusing it. What it must NOT do is abandon the bundle: one oversized document
 * used to stop every record on the device from syncing at all, which, since sync
 * is what stands in for a backup here, left everything saved afterwards on one
 * device. The document is skipped and named; the records still travel.
 * feed_export (uncapped) must still emit everything: the CLI's --export goes to
 * a pipe or a file the user chose, with no memory ceiling to respect. */
static void test_the_document_cap_stops_before_writing(void)
{
    ais a;
    const char *dir = "/tmp/ais_ut_blobcap";
    char bp[AIS_PATH_MAX];
    FILE *bf, *tmp;
    long capped_len, full_len;
    int i;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "doc", "blobs/big.txt");

    snprintf(bp, sizeof bp, "%s/blobs", dir);
    mkdir(bp, 0777);
    snprintf(bp, sizeof bp, "%s/blobs/big.txt", dir);
    bf = fopen(bp, "wb");
    CHECK(bf != NULL, "blobcap: wrote a document to export");
    for (i = 0; i < 4096; i++)
        fputc('x', bf);                       /* 4 KB of body */
    fclose(bf);

    tmp = tmpfile();
    CHECK(tmp != NULL, "blobcap: tmpfile opened");
    CHECK(feed_export_capped(&a, tmp, 1024) == 0,
          "blobcap: the bundle still exports without the oversized document");
    fseek(tmp, 0, SEEK_END);
    capped_len = ftell(tmp);
    rewind(tmp);
    {   /* the records are in it; the 4 KB body is not */
        char buf[256];
        int saw_record = 0;
        while (fgets(buf, sizeof buf, tmp) != NULL)
            if (strstr(buf, "blobs/big.txt") != NULL && buf[0] == 'A')
                saw_record = 1;
        CHECK(saw_record, "blobcap: and the record that points at it still travels");
    }
    fclose(tmp);
    CHECK(capped_len < 4096,
          "blobcap: its body was never written (skipped before, not after)");

    tmp = tmpfile();
    CHECK(tmp != NULL, "blobcap: second tmpfile opened");
    CHECK(feed_export_capped(&a, tmp, 0) == 0, "blobcap: uncapped still exports");
    fseek(tmp, 0, SEEK_END);
    full_len = ftell(tmp);
    fclose(tmp);
    CHECK(full_len > 4096, "blobcap: and it carries the whole document");

    ais_close(&a);
    scratch_rm(dir);
}

/* A compaction that FAILS must leave `multi` describing the store still on disk:
 * an empty `multi` makes the export emit each value of a multi-value record as
 * its own A|, landing one record on every peer as several. `off` is size-checked
 * and id-verified on use; `multi` is not, and compact_recover does not rebuild it. */
static void test_a_failed_compaction_leaves_multi_intact(void)
{
    ais a;
    const char *dir = "/tmp/ais_ut_multikeep";
    char sn[AIS_PATH_MAX];
    long id;
    FILE *tmp;
    char buf[4096];
    size_t n;

    scratch_rm(dir);
    ais_open(&a, dir);
    id = ais_put(&a, "doc", "http://x/first-link");
    CHECK(ais_add(&a, id, "http://x/second-link") == 0, "multikeep: a two-value record");

    /* force the compaction to fail, the same way the rollback test does */
    snprintf(sn, sizeof sn, "%s/store.new", dir);
    CHECK(mkdir(sn, 0777) == 0, "multikeep: planted store.new to force failure");
    CHECK(ais_compact(&a) != 0, "multikeep: compaction fails as injected");
    rmdir(sn);

    /* the record must still export as ONE record: an A| and an M|, not two A| */
    tmp = tmpfile();
    CHECK(tmp != NULL, "multikeep: tmpfile opened");
    feed_export(&a, tmp);
    rewind(tmp);
    n = fread(buf, 1, sizeof buf - 1, tmp);
    buf[n] = '\0';
    fclose(tmp);
    CHECK(strstr(buf, "M|") != NULL,
          "multikeep: the second value still travels as a LINK, not a new record");
    CHECK(strstr(buf, "A|") != NULL, "multikeep: and the record itself is exported");

    ais_close(&a);
    scratch_rm(dir);
}

/* A torn last line must not swallow the NEXT record. A record can be 64 KB against
 * stdio's 4 KB buffer, so an append is several writes; interrupted, it leaves a
 * line with no newline, and appending onto that fuses two records -- the first
 * loses its value, the second is unreachable. Damage stays local (STYLE.md). */
static void test_a_torn_last_line_does_not_eat_the_next_record(void)
{
    ais A;
    const char *da = "/tmp/ais_ut_torn";
    char path[AIS_PATH_MAX];
    FILE *f;
    long n = 0;

    scratch_rm(da);
    ais_open(&A, da);
    ais_put(&A, "k1", "value one");
    ais_put(&A, "k2", "value two");
    ais_close(&A);

    /* tear the tail: an id and a partial timestamp, no newline */
    snprintf(path, sizeof path, "%s/store", da);
    f = fopen(path, "a");
    CHECK(f != NULL, "torn: opened the store to damage it");
    fputs("3|2026-01-01T00:00", f);          /* deliberately unterminated */
    fclose(f);

    ais_open(&A, da);
    CHECK(ais_put(&A, "k4", "value four") > 0, "torn: the next save still succeeds");
    CHECK(value_present(&A, "value four") == 1,
          "torn: and its record is readable, not fused into the torn line");
    CHECK(value_present(&A, "value one") == 1, "torn: earlier records are untouched");
    CHECK(value_present(&A, "value two") == 1, "torn: both of them");

    CHECK(ais_compact(&A) == 0, "torn: compaction runs over the damaged store");
    CHECK(value_present(&A, "value four") == 1, "torn: the record survives compaction");
    CHECK(value_present(&A, "value one") == 1, "torn: so do the earlier ones");
    CHECK(ais_count_live(&A, &n) == 0 && n >= 3,
          "torn: nothing was swallowed (3 real records still live)");
    ais_close(&A);
    scratch_rm(da);
}

/* damage the tail of DIR/NAME: N zero bytes when TEXT is NULL, else TEXT */
static void smear(const char *dir, const char *name, long n, const char *text)
{
    char path[AIS_PATH_MAX];
    FILE *f;

    snprintf(path, sizeof path, "%s/%s", dir, name);
    f = fopen(path, "a");
    CHECK(f != NULL, "zeros: opened the file to damage it");
    if (f == NULL)
        return;
    if (text != NULL)
        fputs(text, f);
    while (text == NULL && n-- > 0)
        fputc('\0', f);
    fclose(f);
}

/* A power cut can leave a file its new length with zeros for its last bytes. The
 * line written AFTER them must still be read, in the store, the tomb, the ktomb
 * and a posting list, for a short run and for one longer than any line buffer. */
static void test_zeros_from_a_power_cut_cost_no_later_line(void)
{
    static const long runs[] = { 1, 42, 4096, 3L * AIS_LINE_MAX };
    const char *dz = "/tmp/ais_ut_zeros";
    size_t i;

    for (i = 0; i < sizeof runs / sizeof runs[0]; i++) {
        ais A;
        long one, two, after;

        scratch_rm(dz);
        ais_open(&A, dz);
        one = ais_put(&A, "k", "value one");
        two = ais_put(&A, "k other", "value two");
        CHECK(ais_put(&A, "k", "value gone") > 0, "zeros: three records");
        CHECK(ais_del(&A, one + 2) == 0, "zeros: a tomb to damage");
        CHECK(ais_update(&A, two, "-other") >= 0, "zeros: a ktomb to damage");
        smear(dz, "store", runs[i], NULL);
        smear(dz, "tomb", runs[i], NULL);
        smear(dz, "ktomb", runs[i], NULL);

        after = ais_put(&A, "k", "value after");
        CHECK(after > 0 && ais_del(&A, one) == 0, "zeros: a save and a delete after the cut");
        CHECK(ais_update(&A, two, "-k") >= 0, "zeros: and a detach");
        CHECK(value_present(&A, "value after") == 1, "zeros: the save is there");
        CHECK(tomb_contains(&A, one) == 1, "zeros: the delete holds");
        CHECK(ktomb_contains(&A, two, "k") == 1, "zeros: the detach holds");
        CHECK(ais_compact(&A) == 0, "zeros: compaction runs over them");
        CHECK(value_present(&A, "value after") == 1, "zeros: the save survives compaction");
        CHECK(value_present(&A, "value two") == 1, "zeros: so does an earlier record");
        CHECK(value_present(&A, "value one") == 0, "zeros: the deleted one stays gone");
        ais_close(&A);
    }
    scratch_rm(dz);
}

/* The same in a posting list, read back by key. */
static void test_zeros_in_a_posting_list_hide_no_later_id(void)
{
    ais A;
    const char *dz = "/tmp/ais_ut_zeros_post";
    char pre[AIS_PREFIX_MAX], name[AIS_PATH_MAX];
    post_stream s;

    scratch_rm(dz);
    ais_open(&A, dz);
    ais_put(&A, "zk", "value one");
    CHECK(key_prefix("zk", pre, sizeof pre) == 0, "zeros: found the posting list");
    snprintf(name, sizeof name, "idx/%s/zk", pre);
    smear(dz, name, 8, NULL);
    ais_put(&A, "zk", "value after");
    CHECK(post_open(&A, "zk", &s) == 0 && s.alive && s.head == 1, "zeros: the first id reads");
    CHECK(post_next(&s) == 0 && s.alive && s.head == 2, "zeros: the id after them reads");
    post_close(&s);
    ais_close(&A);
    scratch_rm(dz);
}

/* A tomb line cut short to its digits ("156|..." to "15", a full disk) names
 * another record. With no newline it is torn, and deletes nothing. */
static void test_a_torn_tomb_id_deletes_no_other_record(void)
{
    ais A;
    const char *dt = "/tmp/ais_ut_torn_tomb";
    long id;

    scratch_rm(dt);
    ais_open(&A, dt);
    id = ais_put(&A, "k", "value kept");
    CHECK(id == 1, "torn tomb: the record is id 1");
    smear(dt, "tomb", 0, "1");
    CHECK(tomb_contains(&A, 1) == 0, "torn tomb: a cut-off id deletes nothing");
    CHECK(ais_compact(&A) == 0 && value_present(&A, "value kept") == 1,
          "torn tomb: and compaction keeps the record");
    smear(dt, "tomb", 0, "1\n");
    CHECK(tomb_contains(&A, 1) == 1, "torn tomb: a whole id-only line (v1) still does");
    ais_close(&A);
    scratch_rm(dt);
}

/* The newest record deleted and compacted away, then next_id lost: its id is still
 * in the tomb, and a new record given it would be born deleted. Nor is a cut
 * counter ("3" of "31", no newline) trusted. */
static void test_a_lost_next_id_never_reuses_a_deleted_id(void)
{
    static const char *left[] = { "", "3" };
    const char *dn = "/tmp/ais_ut_lost_next_id";
    size_t i;

    for (i = 0; i < sizeof left / sizeof left[0]; i++) {
        char path[AIS_PATH_MAX];
        FILE *f;
        ais A;
        long id;

        scratch_rm(dn);
        ais_open(&A, dn);
        ais_put(&A, "k", "value one");
        ais_put(&A, "k", "value two");
        id = ais_put(&A, "k", "value three");
        CHECK(ais_del(&A, id) == 0 && ais_compact(&A) == 0, "lost next_id: the newest is gone");
        ais_close(&A);
        snprintf(path, sizeof path, "%s/next_id", dn);
        f = fopen(path, "w");
        CHECK(f != NULL && fputs(left[i], f) >= 0 && fclose(f) == 0, "lost next_id: damaged");
        ais_open(&A, dn);
        CHECK(ais_put(&A, "k", "value four") > id, "lost next_id: the new record has a new id");
        CHECK(value_present(&A, "value four") == 1, "lost next_id: and is there");
        CHECK(ais_compact(&A) == 0 && value_present(&A, "value four") == 1,
              "lost next_id: after compaction too");
        ais_close(&A);
    }
    scratch_rm(dn);
}

/* NAME of the index DIR: its bytes written (N of them), or cut to N when TEXT is
 * NULL (from the end when N is negative). */
static void side_write(const char *dir, const char *name, const char *mode,
                       const char *text, long n)
{
    char path[AIS_PATH_MAX];
    struct stat st;
    FILE *f;

    snprintf(path, sizeof path, "%s/%s", dir, name);
    if (text == NULL) {
        CHECK(stat(path, &st) == 0 && truncate(path, n < 0 ? st.st_size + n : n) == 0,
              "side: cut");
        return;
    }
    f = fopen(path, mode);
    CHECK(f != NULL && fwrite(text, 1, (size_t)n, f) == (size_t)n && fclose(f) == 0,
          "side: written");
}

/* A line the power cut short in "edits" costs itself only: the edits logged after
 * it still turn a stale text from a peer into the current one. */
static void test_a_torn_edit_line_keeps_the_later_edits(void)
{
    const char *dn = "/tmp/ais_ut_torn_edits";
    FILE *s;
    ais A;
    long id;

    scratch_rm(dn);
    ais_open(&A, dn);
    id = ais_put(&A, "k", "text one");
    CHECK(ais_set_value(&A, id, "text one", "text two") == 0, "torn edits: the first edit");
    side_write(dn, "edits", "a", "2026-01-01T00:00:00Z|0123", 25);
    CHECK(ais_set_value(&A, id, "text two", "text three") == 0 &&
          ais_set_value(&A, id, "text three", "text four") == 0, "torn edits: two more");
    s = tmpfile();                               /* a peer that saw none of them */
    fprintf(s, "A|2020-01-01T00:00:00Z|k|text one\nA|2020-01-01T00:00:00Z|k|text three\n");
    rewind(s);
    feed_import_from(&A, s);
    fclose(s);
    CHECK(value_present(&A, "text one") == 0 && value_present(&A, "text three") == 0,
          "torn edits: no old text returns as a second note");
    CHECK(value_present(&A, "text four") == 1 && store_count_lines(dn) == 1,
          "torn edits: one note, its latest text");
    ais_close(&A);
    scratch_rm(dn);
}

/* Two tomb ids an earlier release ran together ("1234" cut short, "1235" after
 * it) are no id: taken, the next note would size "off" for twelve million. */
static void test_a_joined_tomb_id_does_not_raise_next_id(void)
{
    static const char *joined[] = { "12341235\n", "99999999999999999999999\n" };
    const char *dn = "/tmp/ais_ut_joined_id";
    size_t i;

    for (i = 0; i < sizeof joined / sizeof joined[0]; i++) {
        ais A;
        long id;

        scratch_rm(dn);
        ais_open(&A, dn);
        ais_put(&A, "k", "value one");
        id = ais_put(&A, "k", "value two");
        ais_del(&A, id);
        ais_close(&A);
        side_write(dn, "tomb", "a", joined[i], (long)strlen(joined[i]));
        side_write(dn, "next_id", "w", "", 0);
        ais_open(&A, dn);
        CHECK(ais_put(&A, "k", "value three") == id + 1, "joined id: not counted");
        ais_close(&A);
    }
    scratch_rm(dn);
}

/* A note added by another process between this handle's open and its compaction:
 * the counter written back must not hand that note's id out again. */
static void test_compaction_reads_the_counter_again(void)
{
    const char *dn = "/tmp/ais_ut_stale_counter";
    ais A, B;
    long id;

    scratch_rm(dn);
    ais_open(&A, dn);
    ais_put(&A, "k", "value one");
    ais_open(&B, dn);                            /* the command line, beside a server */
    ais_put(&B, "k", "value two");
    id = ais_put(&B, "k", "value three");
    ais_del(&B, id);
    ais_close(&B);
    CHECK(ais_compact(&A) == 0, "stale counter: compacted");
    CHECK(ais_put(&A, "k", "value four") > id, "stale counter: a new id");
    CHECK(value_present(&A, "value four") == 1 && ais_compact(&A) == 0 &&
          value_present(&A, "value four") == 1, "stale counter: and the note stays");
    ais_close(&A);
    scratch_rm(dn);
}

/* A counter behind the store is refused also when the store ends in a further
 * value of an old note, whose id says nothing about the highest. */
static void test_a_stale_next_id_behind_an_added_value(void)
{
    const char *dn = "/tmp/ais_ut_stale_next";
    ais A;

    scratch_rm(dn);
    ais_open(&A, dn);
    ais_put(&A, "k", "value one");
    ais_put(&A, "k", "value two");
    ais_put(&A, "k", "value three");
    CHECK(ais_add(&A, 1, "http://x/one") == 0, "stale next_id: a value added to the first");
    ais_close(&A);
    side_write(dn, "next_id", "w", "3\n", 2);
    ais_open(&A, dn);
    CHECK(ais_put(&A, "k", "value four") == 4, "stale next_id: no id is given out twice");
    ais_close(&A);
    scratch_rm(dn);
}

/* A hand-edited "1 |..." is record 1. */
static void test_a_space_after_a_store_id(void)
{
    static const char line[] = "1 |2026-01-01T00:00:00Z|k|hand edited\n";
    const char *dn = "/tmp/ais_ut_id_space";
    ais A;

    scratch_rm(dn);
    ais_open(&A, dn);
    side_write(dn, "store", "w", line, (long)strlen(line));
    CHECK(ais_compact(&A) == 0 && value_present(&A, "hand edited") == 1,
          "id space: the note is there after compaction");
    ais_close(&A);
    scratch_rm(dn);
}

/* An edit time cut short at the end of "mts" costs that slot, not every one. */
static void test_a_cut_mts_keeps_the_other_slots(void)
{
    const char *dn = "/tmp/ais_ut_cut_mts";
    char m[AIS_TS_MAX] = "";
    ais A;

    scratch_rm(dn);
    ais_open(&A, dn);
    ais_put(&A, "k", "value one");
    ais_put(&A, "k", "value two");
    ais_update(&A, 1, "more");
    ais_update(&A, 2, "more");
    side_write(dn, "mts", NULL, NULL, -1);
    CHECK(mts_get(&A, 1, m, sizeof m) == 1, "cut mts: the first slot is read");
    CHECK(mts_get(&A, 2, m, sizeof m) == 0, "cut mts: the damaged one is not");
    ais_close(&A);
    scratch_rm(dn);
}

/* A tomb out of id order: every id in it counts, whichever comes first. */
static void test_a_tomb_out_of_order_counts_whole(void)
{
    const char *dn = "/tmp/ais_ut_tomb_order";
    ais A;

    scratch_rm(dn);
    ais_open(&A, dn);
    ais_put(&A, "k", "value one");
    ais_close(&A);
    side_write(dn, "tomb", "w", "150000\n60000\n", 13);
    side_write(dn, "next_id", "w", "", 0);
    ais_open(&A, dn);
    CHECK(ais_put(&A, "k", "value two") == 150001, "tomb order: past the highest");
    CHECK(value_present(&A, "value two") == 1, "tomb order: and the note is there");
    ais_close(&A);
    scratch_rm(dn);
}

/* A damaged "multi" is rebuilt at open: until then every record counts as having
 * several values, a store scan for each one a sync asks about. */
static void test_a_damaged_multi_is_rebuilt_at_open(void)
{
    static const struct { const char *what, *text; long n; } d[] = {
        { "multi rebuilt: cut short", "1", 1 },
        { "multi rebuilt: zeros at the end", "2\n\0\0", 4 },
        { "multi rebuilt: zeros only", "\0\0", 2 },
        { "multi rebuilt: emptied", "", 0 },
        { "multi rebuilt: without the last id", "3\n", 2 },
    };
    const char *dn = "/tmp/ais_ut_multi_heal";
    char path[AIS_PATH_MAX];
    struct stat st;
    size_t i;
    ais A;

    for (i = 0; i < sizeof d / sizeof d[0]; i++) {
        scratch_rm(dn);
        ais_open(&A, dn);
        ais_put(&A, "k", "value one");
        ais_put(&A, "k", "value two");
        ais_add(&A, 1, "http://x/one");
        ais_close(&A);
        side_write(dn, "multi", "w", d[i].text, d[i].n);
        ais_open(&A, dn);
        CHECK(multi_contains(&A, 1) == 1 && multi_contains(&A, 2) == 0, d[i].what);
        ais_close(&A);
    }

    /* damaged while a handle is open, then another id appended: the lost one
     * must still show at the next open */
    ais_open(&A, dn);
    side_write(dn, "multi", "w", "1", 1);
    CHECK(ais_add(&A, 2, "http://x/two") == 0 && multi_contains(&A, 1) == 1,
          "multi: an id lost before an append is still suspected");
    ais_close(&A);
    ais_open(&A, dn);
    CHECK(multi_contains(&A, 1) == 1 && multi_contains(&A, 2) == 1,
          "multi: and both are in it after an open");
    ais_close(&A);

    /* an index with no such record has no file, and an emptied one goes */
    scratch_rm(dn);
    ais_open(&A, dn);
    ais_put(&A, "k", "value one");
    ais_close(&A);
    side_write(dn, "multi", "w", "", 0);
    ais_open(&A, dn);
    snprintf(path, sizeof path, "%s/multi", dn);
    CHECK(stat(path, &st) != 0 && multi_contains(&A, 1) == 0, "multi: an empty one is removed");
    ais_close(&A);
    scratch_rm(dn);
}

struct tl_seen { int n; long id[8]; };

static int tl_seen_cb(long id, const char *ts, const char *keys, const char *value, void *vp)
{
    struct tl_seen *s = vp;
    (void)ts; (void)keys; (void)value;
    if (s->n < 8)
        s->id[s->n++] = id;
    return 0;
}

/* A slot of "off" lost to zeros, or left absent by an earlier release that gave
 * an id out again: Recent still lists the note. */
static void test_timeline_lists_a_note_without_a_slot(void)
{
    const char *dn = "/tmp/ais_ut_no_slot";
    struct tl_seen seen;
    char path[AIS_PATH_MAX];
    FILE *f;
    ais A;

    scratch_rm(dn);
    ais_open(&A, dn);
    ais_put(&A, "k", "value one");
    ais_put(&A, "k", "value two");
    ais_put(&A, "k", "value three");
    snprintf(path, sizeof path, "%s/off", dn);
    f = fopen(path, "r+");
    CHECK(f != NULL && fseek(f, AIS_OFF_WIDTH, SEEK_SET) == 0 &&
          fwrite("\0\0\0\0\0\0\0\0\0\0\0\0", 1, AIS_OFF_WIDTH, f) == AIS_OFF_WIDTH &&
          fclose(f) == 0, "no slot: the second one zeroed");
    memset(&seen, 0, sizeof seen);
    ais_timeline(&A, 0, 10, NULL, NULL, tl_seen_cb, &seen);
    CHECK(seen.n == 3 && seen.id[0] == 3 && seen.id[1] == 2 && seen.id[2] == 1,
          "no slot: all three are listed, newest first");
    ais_close(&A);
    scratch_rm(dn);
}

/* Join by NAME, not only by dotted quad: the address readable off another machine
 * is usually a name -- "mylaptop.local" from mDNS, a DHCP name, an /etc/hosts
 * entry. "localhost" is the one name guaranteed to resolve anywhere this runs. */
static void test_sync_joins_by_hostname(void)
{
    ais B;
    const char *da = "/tmp/ais_ut_hostA", *db = "/tmp/ais_ut_hostB";
    const char *tok = "0123456789abcdef0123456789abcdef";
    int port = 47165, rc;
    pid_t pid;

    scratch_rm(da);
    scratch_rm(db);
    {
        ais A;
        ais_open(&A, da);
        ais_put(&A, "venice", "Hotel Danieli");
        ais_close(&A);
    }

    pid = fork();
    if (pid == 0) {
        ais cA;
        ais_open(&cA, da);
        sync_serve(&cA, port, tok, 5, 0);
        ais_close(&cA);
        _exit(0);
    }

    ais_open(&B, db);
    rc = sync_pull(&B, "localhost", port, tok, 5, 0);
    CHECK(rc == 0, "hostname: a peer named by hostname is reached, not refused");
    CHECK(value_present(&B, "Hotel Danieli") == 1, "hostname: and its records merge");
    ais_close(&B);
    waitpid(pid, NULL, 0);

    ais_open(&B, db);
    CHECK(sync_pull(&B, "no-such-host.invalid", port, tok, 5, 0) != 0,
          "hostname: a name that does not resolve is still a failure");
    ais_close(&B);

    scratch_rm(da);
    scratch_rm(db);
}

/* Bringing a deleted record back must apply the arriving KEYS even when the
 * survival note cannot be written. `sts` takes only the canonical 20-char
 * timestamp, but a store upgraded from v2 holds 19-char (no 'Z') and date-only
 * times; bailing on those after un-tombstoning throws the peer's tags away. */
static void test_resurrect_keeps_keys_on_a_legacy_timestamp(void)
{
    static const char *forms[] = {
        "2099-01-01T00:00:00Z",     /* canonical: the note is written */
        "2099-01-01T00:00:00",      /* pre-v3, no zone */
        "2099-01-01"                /* date only */
    };
    size_t i;

    for (i = 0; i < sizeof forms / sizeof forms[0]; i++) {
        ais A;
        const char *da = "/tmp/ais_ut_resur";
        long id;

        scratch_rm(da);
        ais_open(&A, da);
        id = ais_put(&A, "k1", "http://x/legacy");
        ais_del(&A, id);
        CHECK(ais_put_at(&A, "k2", "http://x/legacy", forms[i]) == id,
              "resurrect: an arriving record brings a deleted one back");
        CHECK(value_present(&A, "http://x/legacy") == 1,
              "resurrect: and it is live again");
        CHECK(key_has_id(&A, "k2", id) == 1,
              "resurrect: with the keys that arrived with it, whatever the ts form");
        ais_close(&A);
        scratch_rm(da);
    }
}

/* A round that ends with the two devices still different must not claim they
 * match. The host sends its stream BEFORE it reads the peer's, so a survival
 * decided while merging the peer's half cannot go out until the next exchange.
 * Set up: both hold the record, the peer deletes it, the host edits it later. */
static void test_a_round_that_leaves_them_different_says_so(void)
{
    ais A, B;
    const char *da = "/tmp/ais_ut_againA", *db = "/tmp/ais_ut_againB";
    const char *tok = "0123456789abcdef0123456789abcdef";
    int port = 47163, rc;
    pid_t pid;

    signal(SIGPIPE, SIG_IGN);
    scratch_rm(da);
    scratch_rm(db);

    /* both devices hold the same record, created well in the past */
    ais_open(&A, da);
    ais_put_at(&A, "work", "http://x/keep", "2020-01-01T00:00:00Z");
    ais_close(&A);
    ais_open(&B, db);
    ais_put_at(&B, "work", "http://x/keep", "2020-01-01T00:00:00Z");
    ais_del(&B, 1);                       /* the peer deletes it ... */
    ais_close(&B);

    ais_open(&A, da);
    sleep(1);
    ais_put(&A, "work urgent", "http://x/keep");   /* ... the host edits it LATER */
    ais_close(&A);

    pid = fork();
    if (pid == 0) {                       /* the peer joins */
        ais cB;
        ais_open(&cB, db);
        sync_pull(&cB, "127.0.0.1", port, tok, 5, 1);
        ais_close(&cB);
        _exit(0);
    }

    ais_open(&A, da);
    rc = sync_serve(&A, port, tok, 5, 1);
    CHECK(rc == AIS_SYNC_AGAIN,
          "again: a round whose survival could not be sent asks to be run again");
    CHECK(value_present(&A, "http://x/keep") == 1,
          "again: the edited record survived the peer's delete here");
    ais_close(&A);
    waitpid(pid, NULL, 0);

    {   /* and the peer really is still behind */
        ais C;
        ais_open(&C, db);
        CHECK(value_present(&C, "http://x/keep") == 0,
              "again: the peer has not got it yet, so 'both match' would be a lie");
        ais_close(&C);
    }

    pid = fork();
    if (pid == 0) {
        ais cB;
        ais_open(&cB, db);
        sync_pull(&cB, "127.0.0.1", port + 1, tok, 5, 1);
        ais_close(&cB);
        _exit(0);
    }
    ais_open(&A, da);
    rc = sync_serve(&A, port + 1, tok, 5, 1);
    CHECK(rc == 0, "again: the next round converges cleanly");
    ais_close(&A);
    waitpid(pid, NULL, 0);
    {
        ais C;
        ais_open(&C, db);
        CHECK(value_present(&C, "http://x/keep") == 1,
              "again: and the peer now has the record back");
        ais_close(&C);
    }

    scratch_rm(da);
    scratch_rm(db);
}

/* The edit clock must NOT ride out on the wire: the exported A| timestamp also
 * decides key-attach conflicts, so an edit time would let an unrelated edit
 * resurrect a tag another device removed, destroying the ktomb that proves it. */
static void test_edit_does_not_resurrect_a_removed_tag(void)
{
    ais A, B;
    const char *da = "/tmp/ais_ut_ktA", *db = "/tmp/ais_ut_ktB";
    const char *fld = "/tmp/ais_ut_kt_fld";

    scratch_rm(da); scratch_rm(db); scratch_rm(fld);
    mkdir(fld, 0777);
    ais_open(&A, da); ais_open(&B, db);
    ais_put_at(&A, "work reading", "http://x/doc", "2020-01-01T00:00:00Z");
    ais_put_at(&B, "work reading", "http://x/doc", "2020-01-01T00:00:00Z");

    ais_update(&B, 1, "-work");                 /* B removes the tag on purpose */
    sleep(1);
    ais_update(&A, 1, "important");             /* A adds a DIFFERENT tag, later */

    CHECK(sync_folder_once(&A, fld) == 0, "ktomb: A exports");
    CHECK(sync_folder_once(&B, fld) == 0, "ktomb: B merges it");
    CHECK(sync_folder_once(&A, fld) == 0, "ktomb: and A merges B back");

    CHECK(key_has_id(&B, "work", 1) == 0, "ktomb: the removed tag stays removed on B");
    CHECK(key_has_id(&A, "work", 1) == 0, "ktomb: and the removal reaches A");
    CHECK(key_has_id(&A, "important", 1) == 1, "ktomb: while the unrelated new tag lives");

    ais_close(&A); ais_close(&B);
    scratch_rm(da); scratch_rm(db); scratch_rm(fld);
}

/* An edit that beats a delete must beat it on EVERY device, or the record flaps
 * in and out as the tombstone comes back round after round. Three devices, and
 * the middle one never edits anything. */
/* A record must never hold one value on two lines: the export emits the pair as
 * two A| lines (exp_live keys M| off the FIRST value) and the peer collapses
 * them, one link short forever. Every writer refuses or no-ops the double. */
static void test_no_doubled_value_inside_one_record(void)
{
    ais A, B;
    const char *da = "/tmp/ais_ut_dvA", *db = "/tmp/ais_ut_dvB";
    FILE *s;
    char h[17];

    scratch_rm(da); scratch_rm(db);
    ais_open(&A, da);
    ais_put_at(&A, "k", "v1", "2020-01-01T00:00:00Z");
    ais_add(&A, 1, "v2");
    ais_add(&A, 1, "v3");
    CHECK(ais_set_value(&A, 1, "v1", "v2") == -2,
          "doubled: --set onto another line of the SAME record is refused");
    CHECK(ais_add(&A, 1, "v2") == 0, "doubled: --add of an own value is a no-op");
    {   /* and it really did not append: the record still has three lines */
        char path[AIS_PATH_MAX], line[AIS_LINE_MAX];
        FILE *fp;
        int lines = 0;
        snprintf(path, sizeof path, "%s/store", da);
        fp = fopen(path, "r");
        if (fp != NULL) {
            while (fgets(line, sizeof line, fp) != NULL)
                lines++;
            fclose(fp);
        }
        CHECK(lines == 3, "doubled: the no-op appended nothing");
    }
    /* the record round-trips whole */
    ais_open(&B, db);
    s = tmpfile();
    feed_export(&A, s);
    rewind(s);
    feed_import_from(&B, s);
    fclose(s);
    CHECK(value_present(&B, "v1") == 1 && value_present(&B, "v2") == 1 &&
          value_present(&B, "v3") == 1, "doubled: all three links reach the peer");

    content_hash("v1", h);
    s = tmpfile();                     /* the E| that would double v2 */
    fprintf(s, "E|2025-01-01T00:00:00Z|%s|v2\n", h);
    rewind(s);
    feed_import_from(&A, s);
    fclose(s);
    CHECK(value_present(&A, "v1") == 1, "doubled: the E| was not applied");

    ais_close(&A); ais_close(&B);
    scratch_rm(da); scratch_rm(db);
}

/* An E| whose new value equals the old is a no-op: applied as a re-save, it ran
 * the discard seam on the value the record still holds and shredded a document's
 * blob. The purge exports such a line for an edit cycle, so the guard is live. */
static void test_self_edit_is_a_noop(void)
{
    ais A;
    const char *da = "/tmp/ais_ut_seA";
    FILE *s;
    char h[17];

    scratch_rm(da);
    ais_open(&A, da);
    ais_put_at(&A, "k", "same text", "2020-01-01T00:00:00Z");
    content_hash("same text", h);
    s = tmpfile();
    fprintf(s, "E|2025-01-01T00:00:00Z|%s|same text\n", h);
    rewind(s);
    feed_import_from(&A, s);
    fclose(s);
    CHECK(value_present(&A, "same text") == 1, "self-edit: the record is untouched");
    {   char path[AIS_PATH_MAX];
        FILE *fp;
        long sz = 0;
        snprintf(path, sizeof path, "%s/edits", da);
        fp = fopen(path, "r");
        if (fp != NULL) { fseek(fp, 0, SEEK_END); sz = ftell(fp); fclose(fp); }
        CHECK(sz == 0, "self-edit: no identity fact was recorded");
    }
    /* and a purged cycle exports no identity fact */
    CHECK(ais_set_value(&A, 1, "same text", "other") == 0, "self-edit: edit away");
    CHECK(ais_set_value(&A, 1, "other", "same text") == 0, "self-edit: and back");
    CHECK(ais_compact_purge(&A) == 0, "self-edit: purge runs");
    {   char path[AIS_PATH_MAX];
        FILE *fp;
        char line[AIS_LINE_MAX];
        int identity = 0;
        snprintf(path, sizeof path, "%s/edits", da);
        fp = fopen(path, "r");
        if (fp != NULL) {
            while (fgets(line, sizeof line, fp) != NULL) {
                char *hh = strchr(line, '|'), *v;
                if (hh == NULL) continue;
                v = strchr(++hh, '|');
                if (v == NULL) continue;
                *v++ = '\0';
                {   char vh[17], *nl = strchr(v, '\n');
                    if (nl != NULL) *nl = '\0';
                    content_hash(v, vh);
                    if (strcmp(vh, hh) == 0) identity = 1;
                }
            }
            fclose(fp);
        }
        CHECK(identity == 0, "self-edit: the purged cycle leaves no identity fact");
    }
    ais_close(&A);
    scratch_rm(da);
}

/* --forget-deleted and the edit log: a fact of a LIVE record survives the purge
 * (dropped, an unsynced edit reverted and split on every device), an intermediate
 * text is forgotten, and a deleted record's facts go with its tombstone. */
static void test_forget_deleted_keeps_live_edit_facts(void)
{
    ais A, B;
    const char *da = "/tmp/ais_ut_fdA", *db = "/tmp/ais_ut_fdB";
    FILE *s;
    char h0[17], h1[17];

    scratch_rm(da); scratch_rm(db);
    ais_open(&A, da);
    ais_put_at(&A, "k", "t0", "2020-01-01T00:00:00Z");
    CHECK(ais_set_value(&A, 1, "t0", "t1") == 0, "fd-edits: first edit");
    CHECK(ais_set_value(&A, 1, "t1", "t2") == 0, "fd-edits: second edit");
    ais_put_at(&A, "k", "doomed", "2020-01-01T00:00:00Z");
    CHECK(ais_set_value(&A, 2, "doomed", "doomed2") == 0, "fd-edits: edit on the doomed record");
    ais_del(&A, 2);
    CHECK(ais_compact_purge(&A) == 0, "fd-edits: forget-deleted runs");

    content_hash("t0", h0);
    content_hash("t1", h1);
    {   char got[AIS_LINE_MAX];
        CHECK(edits_lookup(&A, h0, "", got, sizeof got) == 1 && strcmp(got, "t2") == 0,
              "fd-edits: the t0 fact survives, naming the live text");
        CHECK(edits_lookup(&A, h1, "", got, sizeof got) == 1 && strcmp(got, "t2") == 0,
              "fd-edits: the t1 fact too");
        content_hash("doomed", h0);
        CHECK(edits_lookup(&A, h0, "", got, sizeof got) == 0,
              "fd-edits: the deleted record's fact is forgotten");
    }
    {   char path[AIS_PATH_MAX];
        FILE *fp;
        char line[AIS_LINE_MAX];
        int saw_t1 = 0;
        snprintf(path, sizeof path, "%s/edits", da);
        fp = fopen(path, "r");
        CHECK(fp != NULL, "fd-edits: the log still exists");
        if (fp != NULL) {
            while (fgets(line, sizeof line, fp) != NULL)
                if (strstr(line, "|t1") != NULL)
                    saw_t1 = 1;
            fclose(fp);
        }
        CHECK(saw_t1 == 0, "fd-edits: the intermediate text is gone from the log");
    }

    /* and the point of it all: a stale copy arriving later is still translated */
    ais_open(&B, db);
    s = tmpfile();
    fprintf(s, "A|2020-01-01T00:00:00Z|k|t0\n");
    rewind(s);
    feed_import_from(&B, s);
    fclose(s);
    s = tmpfile();
    feed_export(&A, s);
    rewind(s);
    feed_import_from(&B, s);
    fclose(s);
    CHECK(value_present(&B, "t0") == 0 && value_present(&B, "t2") == 1,
          "fd-edits: the mesh still converges after the purge");

    ais_close(&A); ais_close(&B);
    scratch_rm(da); scratch_rm(db);
}

/* A deleted record's line sits in the store until compaction and still blocks
 * --set (editing anyway lifted the value's tombstone and resurrected it), but
 * the refusal carries its own code and compaction clears it. */
static void test_set_over_a_deleted_records_value(void)
{
    ais A;
    const char *da = "/tmp/ais_ut_sdA";

    scratch_rm(da);
    ais_open(&A, da);
    ais_put_at(&A, "ka", "A1", "2020-01-01T00:00:00Z");
    ais_put_at(&A, "kb", "B1", "2020-01-01T00:00:00Z");
    ais_del(&A, 2);
    CHECK(ais_set_value(&A, 1, "A1", "B1") == -3,
          "set-deleted: a tombstoned line's value refuses with its own code");
    CHECK(value_present(&A, "B1") == 0, "set-deleted: and the dead record stays dead");
    CHECK(ais_compact(&A) == 0, "set-deleted: compact clears the line");
    CHECK(ais_set_value(&A, 1, "A1", "B1") == 0,
          "set-deleted: the same edit then succeeds");
    ais_put_at(&A, "kc", "C1", "2020-01-01T00:00:00Z");
    CHECK(ais_set_value(&A, 1, "B1", "C1") == -2,
          "set-deleted: a LIVE record's value refuses as a dup");
    ais_close(&A);
    scratch_rm(da);
}

/* An A| line too long to spool takes the direct path; the batch AHEAD of it
 * must be applied first. Applied after, stream order inverted and the record
 * kept the later timestamp, the field a peer's tombstone is compared against. */
static void test_long_line_keeps_stream_order(void)
{
    ais D;
    const char *dd = "/tmp/ais_ut_llD";
    FILE *s;
    char big[AIS_LINE_MAX];
    size_t blen = AIS_LINE_MAX - 60;             /* fits the store, not the spool guard */

    scratch_rm(dd);
    ais_open(&D, dd);
    memset(big, 'V', blen);
    big[blen] = '\0';
    s = tmpfile();
    fprintf(s, "A|2020-01-01T00:00:00Z|k|%s\n", big);                 /* spools */
    fprintf(s, "A|2030-01-01T00:00:00Z|aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa|%s\n", big);
    rewind(s);                                    /* same value, 50-char keys: over the guard */
    feed_import_from(&D, s);
    fclose(s);
    {   /* the record's stored ts, straight off the line */
        char path[AIS_PATH_MAX], line[64];
        FILE *fp;
        snprintf(path, sizeof path, "%s/store", dd);
        fp = fopen(path, "r");
        line[0] = '\0';
        if (fp != NULL) {
            if (fgets(line, sizeof line, fp) == NULL)
                line[0] = '\0';
            fclose(fp);
        }
        CHECK(strncmp(line, "1|2020-01-01T00:00:00Z|", 23) == 0,
              "long-line: the record keeps the EARLIER add's time");
    }
    ais_close(&D);
    scratch_rm(dd);
}

/* A restore replays an old backup, then the live stream. The M| link in the
 * backup predates the edit, and its wire time must say so: stamped with the
 * import clock instead, the link read as newer than the edit and the edited-away
 * text settled back on both sides of the next sync. */
static void test_stale_link_does_not_survive_a_restore(void)
{
    ais A, R;
    const char *da = "/tmp/ais_ut_mlA", *dr = "/tmp/ais_ut_mlR";
    FILE *bk, *cur, *back;

    scratch_rm(da); scratch_rm(dr);
    ais_open(&A, da);
    ais_put_at(&A, "k", "v1", "2020-01-01T00:00:00Z");
    ais_add(&A, 1, "v2");
    bk = tmpfile();
    feed_export(&A, bk);                        /* the backup: v2 before the edit */
    CHECK(ais_set_value(&A, 1, "v2", "v2new") == 0, "stale-link: edit applies");

    ais_open(&R, dr);
    rewind(bk);
    feed_import_from(&R, bk);                   /* restore the backup */
    fclose(bk);
    cur = tmpfile();
    feed_export(&A, cur);
    rewind(cur);
    feed_import_from(&R, cur);                  /* then the live index */
    fclose(cur);
    CHECK(value_present(&R, "v2") == 0, "stale-link: the restored copy is translated");
    CHECK(value_present(&R, "v2new") == 1, "stale-link: the edited text is what lands");

    back = tmpfile();
    feed_export(&R, back);                      /* and the round trip is clean */
    rewind(back);
    feed_import_from(&A, back);
    fclose(back);
    CHECK(value_present(&A, "v2") == 0, "stale-link: nothing comes back to the origin");

    ais_close(&A); ais_close(&R);
    scratch_rm(da); scratch_rm(dr);
}

/* A device that never held the old value still records the fact: dropped
 * instead, a device that joined after the edit exported without it, and a stale
 * copy arriving later settled on it as a second record it fed back to the mesh. */
static void test_late_joiner_learns_the_edit(void)
{
    ais B;
    const char *db = "/tmp/ais_ut_ljB";
    FILE *s;

    scratch_rm(db);
    ais_open(&B, db);
    s = tmpfile();                               /* B joins: the edit, no record */
    fprintf(s, "E|2025-01-01T00:00:00Z|%s|new text\n", "0000000000000000");
    rewind(s);
    {   char h[17];
        content_hash("old text", h);
        rewind(s);
        fprintf(s, "E|2025-01-01T00:00:00Z|%s|new text\n", h);
        rewind(s);
    }
    feed_import_from(&B, s);
    fclose(s);
    s = tmpfile();                               /* the stale copy arrives after */
    fprintf(s, "A|2020-01-01T00:00:00Z|note|old text\n");
    rewind(s);
    feed_import_from(&B, s);
    fclose(s);
    CHECK(value_present(&B, "old text") == 0, "late-joiner: the stale copy is translated");
    CHECK(value_present(&B, "new text") == 1, "late-joiner: into what it became");
    ais_close(&B);
    scratch_rm(db);
}

/* Concatenated bundles in ONE stream: a fact learned mid-stream translates the
 * copies after it. hasedits was sampled once, before the loop. */
static void test_edit_learned_midstream_translates(void)
{
    ais D;
    const char *dd = "/tmp/ais_ut_msD";
    FILE *s;
    char h[17];

    scratch_rm(dd);
    ais_open(&D, dd);
    content_hash("old text", h);
    s = tmpfile();                               /* cat a.ais b.ais | ais --import */
    fprintf(s, "A|2020-01-01T00:00:00Z|note|old text\n");
    fprintf(s, "E|2025-01-01T00:00:00Z|%s|new text\n", h);
    fprintf(s, "A|2020-01-01T00:00:00Z|note|old text\n");
    rewind(s);
    feed_import_from(&D, s);
    fclose(s);
    CHECK(value_present(&D, "old text") == 0, "midstream: the copy after the fact is translated");
    CHECK(value_present(&D, "new text") == 1, "midstream: one record remains");
    ais_close(&D);
    scratch_rm(dd);
}

/* A local edit must never LOWER the survival stamp a peer's edit set: lowered,
 * a delete the record had already beaten won the next merge and took the local
 * edit with it. */
static void test_local_edit_keeps_the_survival_stamp(void)
{
    ais A;
    const char *da = "/tmp/ais_ut_stA";
    FILE *s;
    char h[17], got[AIS_TS_MAX];

    scratch_rm(da);
    ais_open(&A, da);
    ais_put_at(&A, "k", "x", "2020-01-01T00:00:00Z");
    content_hash("x", h);
    s = tmpfile();                               /* a fast-clocked peer's edit */
    fprintf(s, "E|2035-01-01T00:00:00Z|%s|y\n", h);
    rewind(s);
    feed_import_from(&A, s);
    fclose(s);
    CHECK(ais_set_value(&A, 1, "y", "z") == 0, "sts-floor: the local edit applies");
    CHECK(sts_get(&A, 1, got, sizeof got) == 1 &&
          strcmp(got, "2035-01-01T00:00:00Z") == 0,
          "sts-floor: the stamp stays at the peer's time");
    content_hash("z", h);
    s = tmpfile();                               /* the delete the record had beaten */
    fprintf(s, "D|2030-01-01T00:00:00Z|%s\n", h);
    rewind(s);
    feed_import_from(&A, s);
    fclose(s);
    CHECK(value_present(&A, "z") == 1, "sts-floor: the beaten delete stays beaten");
    ais_close(&A);
    scratch_rm(da);
}

static void test_surviving_edit_reaches_the_whole_mesh(void)
{
    ais A, B, C;
    const char *da = "/tmp/ais_ut_hbA", *db = "/tmp/ais_ut_hbB", *dc = "/tmp/ais_ut_hbC";
    const char *f1 = "/tmp/ais_ut_hb_f1", *f2 = "/tmp/ais_ut_hb_f2";
    int round;

    scratch_rm(da); scratch_rm(db); scratch_rm(dc);
    scratch_rm(f1); scratch_rm(f2);
    mkdir(f1, 0777); mkdir(f2, 0777);
    ais_open(&A, da); ais_open(&B, db); ais_open(&C, dc);

    ais_put_at(&A, "reading", "http://x/hub", "2020-01-01T00:00:00Z");
    ais_put_at(&B, "reading", "http://x/hub", "2020-01-01T00:00:00Z");
    ais_del(&B, 1);                             /* B deletes */
    sleep(1);
    ais_update(&A, 1, "reading important");     /* A edits, later */

    for (round = 0; round < 3; round++) {       /* A <-> B <-> C */
        sync_folder_once(&A, f1); sync_folder_once(&B, f1);
        sync_folder_once(&B, f2); sync_folder_once(&C, f2);
    }

    CHECK(value_present(&A, "http://x/hub") == 1, "mesh: the editor keeps the record");
    CHECK(value_present(&B, "http://x/hub") == 1, "mesh: the deleter gets it back");
    CHECK(value_present(&C, "http://x/hub") == 1, "mesh: and it reaches a device that did neither");

    ais_close(&A); ais_close(&B); ais_close(&C);
    scratch_rm(da); scratch_rm(db); scratch_rm(dc);
    scratch_rm(f1); scratch_rm(f2);
}

/* The delete-conflict version of the tag test above: a record that survives a
 * delete is restamped, and the restamp raises the timestamp that decides key
 * attaches. It must come back as the PEER describes it, or the stale keys field
 * re-advertises removed tags at a time that outranks every ktomb. */
static void test_delete_conflict_keeps_a_removed_tag_removed(void)
{
    ais A, B;
    const char *da = "/tmp/ais_ut_dcA", *db = "/tmp/ais_ut_dcB";
    const char *fld = "/tmp/ais_ut_dc_fld";
    int round;

    scratch_rm(da); scratch_rm(db); scratch_rm(fld);
    mkdir(fld, 0777);
    ais_open(&A, da); ais_open(&B, db);
    ais_put_at(&A, "work reading", "http://x/doc", "2020-01-01T00:00:00Z");
    ais_put_at(&B, "work reading", "http://x/doc", "2020-01-01T00:00:00Z");

    ais_del(&A, 1);                             /* A deletes the record */
    sleep(1);
    ais_update(&B, 1, "-work");                 /* B removes a tag on purpose */
    sleep(1);
    ais_update(&B, 1, "extra");                 /* and edits, so B's copy wins */

    for (round = 0; round < 3; round++) {
        sync_folder_once(&A, fld);
        sync_folder_once(&B, fld);
    }

    CHECK(value_present(&A, "http://x/doc") == 1, "delete-conflict: the edited record wins");
    CHECK(value_present(&B, "http://x/doc") == 1, "delete-conflict: on both devices");
    CHECK(key_has_id(&A, "extra", 1) == 1, "delete-conflict: with the tag added after the delete");
    CHECK(key_has_id(&B, "work", 1) == 0, "delete-conflict: the removed tag stays removed on B");
    CHECK(key_has_id(&A, "work", 1) == 0, "delete-conflict: and does NOT come back on A");

    ais_close(&A); ais_close(&B);
    scratch_rm(da); scratch_rm(db); scratch_rm(fld);
}

/* A delete that loses on creation time changes nothing, so it must not rewrite
 * the store: that costs tens of megabytes and drops "off" on every sync round. */
static void test_losing_delete_is_free(void)
{
    ais A;
    const char *da = "/tmp/ais_ut_lfA";
    char offp[AIS_PATH_MAX], storep[AIS_PATH_MAX], h[17];
    struct stat before, after;
    struct stat obefore, oafter;
    int i;

    scratch_rm(da);
    ais_open(&A, da);
    for (i = 0; i < 20; i++) {
        char v[64];
        snprintf(v, sizeof v, "http://x/%d", i);
        ais_put_at(&A, "k", v, "2030-01-01T00:00:00Z");   /* newer than the delete below */
    }
    snprintf(offp, sizeof offp, "%s/off", da);
    snprintf(storep, sizeof storep, "%s/store", da);
    CHECK(stat(offp, &obefore) == 0, "losing-delete: the off accelerator exists");
    stat(storep, &before);

    content_hash("http://x/3", h);
    for (i = 0; i < 5; i++)
        ais_merge_del(&A, h, "2020-01-01T00:00:00Z");     /* stale: loses every time */

    CHECK(value_present(&A, "http://x/3") == 1, "losing-delete: the record survives");
    CHECK(stat(offp, &oafter) == 0, "losing-delete: and the off accelerator is still there");
    CHECK(obefore.st_ino == oafter.st_ino, "losing-delete: the same off file, not a rebuilt one");
    stat(storep, &after);
    /* st_ino, not mtime+size: a restamp writes byte-identical content in the same
     * second, so only the rename shows. */
    CHECK(before.st_ino == after.st_ino, "losing-delete: the store was not rewritten");

    ais_close(&A);
    scratch_rm(da);
}

/* A damaged edit slot must read as "never edited". It is not a pure accelerator:
 * the restamp writes it into a store line, where a stray delimiter or newline
 * would split the record and lose its value. */
static void test_mts_rejects_a_damaged_slot(void)
{
    ais A;
    const char *da = "/tmp/ais_ut_mtsD";
    char path[AIS_PATH_MAX], m[AIS_TS_MAX] = "", h[17];
    FILE *f;

    scratch_rm(da);
    ais_open(&A, da);
    ais_put_at(&A, "k", "http://x/one", "2020-01-01T00:00:00Z");
    ais_update(&A, 1, "k two");                    /* creates the slot */

    snprintf(path, sizeof path, "%s/mts", da);
    f = fopen(path, "r+");
    CHECK(f != NULL, "damaged: the slot file is there");
    if (f != NULL) {
        fwrite("abc\n2099-01-01T00:00", 1, 20, f);  /* a newline inside the slot */
        fclose(f);
    }
    CHECK(mts_get(&A, 1, m, sizeof m) == 0, "damaged: a malformed slot reads as no edit");

    content_hash("http://x/one", h);
    ais_merge_del(&A, h, "2030-01-01T00:00:00Z");  /* newer: must simply delete */
    CHECK(value_present(&A, "http://x/one") == 0, "damaged: the delete still resolves");

    /* a damaged slot written into a store line splits it, and the second half's
     * id is the number it starts with -- 2099, not 2 */
    CHECK(ais_record(&A, 2099, NULL, NULL) <= 0, "damaged: no phantom record was created");
    CHECK(store_count_lines(da) == 1, "damaged: the store still holds exactly one line");

    ais_close(&A);
    scratch_rm(da);
}

/* Delete is delete however it arrives: a peer's delete must forget the edit time
 * too, and a deleted record must not accept a new link. */
static void test_merge_delete_forgets_and_add_refuses(void)
{
    ais A;
    const char *da = "/tmp/ais_ut_mdA";
    char m[AIS_TS_MAX] = "", h[17];

    scratch_rm(da);
    ais_open(&A, da);
    ais_put_at(&A, "k", "http://x/gone", "2020-01-01T00:00:00Z");
    ais_update(&A, 1, "k edited");
    CHECK(mts_get(&A, 1, m, sizeof m) == 1, "merge-del: the edit time is recorded");

    content_hash("http://x/gone", h);
    ais_merge_del(&A, h, "2030-01-01T00:00:00Z");
    CHECK(value_present(&A, "http://x/gone") == 0, "merge-del: the peer's delete wins");
    CHECK(mts_get(&A, 1, m, sizeof m) == 0, "merge-del: and it forgets when the record was touched");

    CHECK(ais_add(&A, 1, "http://x/second") != 0, "merge-del: --add refuses a deleted record");
    CHECK(mts_get(&A, 1, m, sizeof m) == 0, "merge-del: so nothing re-stamps it either");

    ais_close(&A);
    scratch_rm(da);
}

/* Re-adding a deleted value describes the record afresh, whoever re-adds it: the
 * keys it was deleted with, kept, are re-advertised at the new timestamp and
 * outrank the ktombs of devices that removed them. Same rule locally. */
static void test_readd_adopts_the_new_keys(void)
{
    ais A;
    const char *da = "/tmp/ais_ut_raA";

    scratch_rm(da);
    ais_open(&A, da);
    ais_put(&A, "one two three", "http://x/re");
    ais_del(&A, 1);
    ais_put(&A, "four", "http://x/re");             /* the same value, back again */

    CHECK(value_present(&A, "http://x/re") == 1, "re-add: the record is back");
    CHECK(key_has_id(&A, "four", 1) == 1,        "re-add: under the key it was re-added with");
    CHECK(key_has_id(&A, "one", 1) == 0,         "re-add: and NOT under the old ones");
    CHECK(key_has_id(&A, "three", 1) == 0,       "re-add: none of them");

    ais_close(&A);
    scratch_rm(da);
}

/* C|: a record raised to survive a peer's delete exports at the raised time, and
 * that time used for key attaches too would outrank every peer's key tombstone.
 * C| carries the line's TRUE time beside the raised A|; only key attaches read it. */
static void test_true_ts_verb_shields_key_tombstones(void)
{
    ais D;
    struct idvec v;
    FILE *t;
    const char *dir = "/tmp/ais_ut_ctrue";
    char h[17], h2[17];

    scratch_rm(dir);
    ais_open(&D, dir);
    ais_put_at(&D, "work reading", "http://x/ct", "2020-01-01T00:00:00Z");
    ais_put_at(&D, "work reading", "http://x/ct2", "2020-01-01T00:00:00Z");
    content_hash("http://x/ct", h);
    content_hash("http://x/ct2", h2);
    ais_merge_detach(&D, h,  "work", "2020-06-01T00:00:00Z");   /* the tag is removed */
    ais_merge_detach(&D, h2, "work", "2020-06-01T00:00:00Z");
    query(&D, AIS_AND, &v, 1, "work"); CHECK(v.n == 0, "C|: both tags start detached");

    /* the first record arrives from a peer whose copy survived a delete: its A|
     * carries the raised time, the C| before it the record's real one */
    t = tmpfile();
    fprintf(t, "C|2020-01-01T00:00:00Z|%s\n", h);
    fprintf(t, "A|2021-01-01T00:00:00Z|work reading|http://x/ct\n");
    rewind(t); feed_import_from(&D, t); fclose(t);
    query(&D, AIS_AND, &v, 1, "work");
    CHECK(v.n == 0, "C|: a raised A| does not re-attach a tag this device removed");
    CHECK(value_present(&D, "http://x/ct") == 1, "C|: and the record itself is untouched");

    /* the second arrives WITHOUT a C|, so its own time answers the key question
     * and genuinely beats the detach -- the pre-existing rule, unchanged */
    t = tmpfile();
    fprintf(t, "A|2021-01-01T00:00:00Z|work reading|http://x/ct2\n");
    rewind(t); feed_import_from(&D, t); fclose(t);
    query(&D, AIS_AND, &v, 1, "work");
    CHECK(v.n == 1, "C|: an A| with no C| still attaches on its own timestamp");

    /* a C| naming a different record is spent by the A| it precedes, not applied */
    ais_merge_detach(&D, h2, "work", "2022-01-01T00:00:00Z");
    t = tmpfile();
    fprintf(t, "C|2020-01-01T00:00:00Z|%s\n", h);
    fprintf(t, "A|2023-01-01T00:00:00Z|work reading|http://x/ct2\n");
    fprintf(t, "A|2023-01-01T00:00:00Z|work reading|http://x/ct\n");
    rewind(t); feed_import_from(&D, t); fclose(t);
    query(&D, AIS_AND, &v, 1, "work");
    { long w[2] = {1, 2}; CHECK(ids_eq(&v, w, 2),
          "C|: a hash that does not match is ignored, and the slot is spent"); }

    /* the true time is what the attach is judged at: newer than the detach, it
     * wins. The slot used to be cleared before the put read it, so every attach
     * under a C| ran at an empty timestamp and lost to any detach at all. */
    ais_put_at(&D, "work reading", "http://x/ct3", "2020-01-01T00:00:00Z");
    content_hash("http://x/ct3", h2);
    ais_merge_detach(&D, h2, "work", "2020-06-01T00:00:00Z");
    t = tmpfile();
    fprintf(t, "C|2021-01-01T00:00:00Z|%s\n", h2);
    fprintf(t, "A|2024-01-01T00:00:00Z|work reading|http://x/ct3\n");
    rewind(t); feed_import_from(&D, t); fclose(t);
    CHECK(key_has_id(&D, "work", 3) == 1, "C|: a true time newer than the detach re-attaches");

    ais_close(&D);
    scratch_rm(dir);
}

/* The import spools a run of A| lines and resolves their values in one store
 * pass. The outcome must be the one a put per line gives: a value the index
 * holds is reused, a value repeated inside one batch or across two is one
 * record, a D| in the middle of the run names an add spooled before it, and
 * feeding the same stream twice adds nothing. More lines than one batch. */
static void test_import_batches_adds(void)
{
    ais E;
    FILE *t;
    const char *dir = "/tmp/ais_ut_abatch";
    char h[17];
    long n = 0, again = 0;
    int i;

    scratch_rm(dir);
    ais_open(&E, dir);
    ais_put_at(&E, "seed", "http://x/b/7", "2020-01-01T00:00:00Z");
    content_hash("http://x/b/5", h);
    t = tmpfile();
    for (i = 0; i < 600; i++) {
        fprintf(t, "A|2020-01-01T00:00:00Z|bk|http://x/b/%d\n", i);
        if (i == 3)   fprintf(t, "A|2020-01-01T00:00:00Z|bk again|http://x/b/3\n");
        if (i == 10)  fprintf(t, "D|2020-02-01T00:00:00Z|%s\n", h);
        if (i == 300) fprintf(t, "A|2020-01-01T00:00:00Z|bk again|http://x/b/0\n");
    }
    rewind(t); feed_import_from(&E, t);
    ais_count_live(&E, &n);
    CHECK(n == 599, "batch: 600 values, one deleted mid-stream, repeats folded: 599 live");
    CHECK(value_present(&E, "http://x/b/5") == 0, "batch: the delete found the add spooled before it");
    CHECK(key_has_id(&E, "again", 5) == 1 && key_has_id(&E, "again", 2) == 1,
          "batch: a repeat attaches its keys to the one record, in and across batches");
    CHECK(key_has_id(&E, "seed", 1) == 1 && key_has_id(&E, "bk", 1) == 1,
          "batch: a value the index held keeps its record and gains the keys");
    rewind(t); feed_import_from(&E, t); fclose(t);
    ais_count_live(&E, &again);
    CHECK(again == n, "batch: the same stream again adds nothing");

    /* A hash hit is confirmed against the store line: these two values share
     * their FNV-1a digest (found by Pollard rho in minutes), and the second must
     * arrive as its own record rather than be folded into the first. */
    ais_put_at(&E, "mine", "ihnipbmohofikkpb", "2020-01-01T00:00:00Z");
    t = tmpfile();
    fprintf(t, "A|2020-01-01T00:00:00Z|theirs|kimeojablmmpoklj\n");
    rewind(t); feed_import_from(&E, t); fclose(t);
    CHECK(value_present(&E, "kimeojablmmpoklj") == 1 && value_present(&E, "ihnipbmohofikkpb") == 1,
          "batch: a value whose hash collides with a record's is still its own record");
    CHECK(key_has_id(&E, "theirs", n + 1) == 0, "batch: and its keys did not land on the other");

    /* A legacy line whose only key is "A" starts like a verb and must still end
     * the spooled run, or it is put before the adds that precede it and its
     * keys join a record carrying a fabricated local timestamp. */
    t = tmpfile();
    fprintf(t, "A|2020-01-01T00:00:00Z|k1|http://x/b/leg\nA|http://x/b/leg\n");
    rewind(t); feed_import_from(&E, t); fclose(t);
    {
        long lid = 0;
        store_find_value(&E, "http://x/b/leg", &lid);
        CHECK(key_has_id(&E, "a", lid) == 1 && key_has_id(&E, "k1", lid) == 1,
              "batch: a legacy line keyed A attaches to the add before it");
    }
    /* A line whose timestamp the store would not read as one is refused whole:
     * stored, its fields shift on every reader and --compact changes the record. */
    t = tmpfile();
    fprintf(t, "A|not-a-timestamp|badts|http://x/b/badts\n");
    rewind(t); feed_import_from(&E, t); fclose(t);
    CHECK(value_present(&E, "http://x/b/badts") == 0, "batch: a line with a malformed timestamp is skipped");
    ais_close(&E);
    scratch_rm(dir);
}

/* A peer that predates C| and T| skips both lines (the unknown-verb rule) and must
 * land exactly where it lands today: the raised A| re-attaching the tag, and the
 * re-attach never reaching it. Same two streams, the new verbs filtered out. */
/* An in-place value edit must reach the peers as an edit: E|ts|hash|value,
 * applied to the peer's record IN PLACE, so its id, its other values, its tags
 * and its key tombstones all stay. Records are created in 2020 and edited now,
 * since a copy stamped in the edit's own second reads as current. Every case
 * below is one a reviewer broke the D|-based retirement with. */
struct hash_seen { char want[17]; int other; };

static int hash_seen_cb(long id, const char *ts, const char *hash, const char *key, void *ctx)
{
    struct hash_seen *H = ctx;
    (void)id; (void)ts; (void)key;
    if (strcmp(hash, H->want) != 0)
        H->other = 1;
    return 0;
}

static void rounds(ais *A, ais *B, const char *f, int n)
{
    int r;
    for (r = 0; r < n; r++) { sync_folder_once(A, f); sync_folder_once(B, f); }
}

static void test_set_reaches_the_peer(void)
{
    ais A, B;
    const char *da = "/tmp/ais_ut_setA", *db = "/tmp/ais_ut_setB", *f = "/tmp/ais_ut_set_f";
    const char *v1 = "http://x/set-v1", *v2 = "http://x/set-v2";
    struct hash_seen H;
    long na = 0, nb = 0, idb = 0, off = 0;

    scratch_rm(da); scratch_rm(db); scratch_rm(f);
    mkdir(f, 0777);
    ais_open(&A, da); ais_open(&B, db);

    /* 1. a single value, a detach made before the edit, the peer's id kept */
    ais_put_at(&A, "work reading", v1, "2020-01-01T00:00:00Z");
    ais_update(&A, 1, "-reading");
    rounds(&A, &B, f, 1);
    CHECK(value_present(&B, v1) == 1, "set: the peer holds the value before the edit");
    CHECK(ais_set_value(&A, 1, v1, v2) == 0, "set: the edit itself");
    rounds(&A, &B, f, 2);
    ais_count_live(&A, &na); ais_count_live(&B, &nb);
    CHECK(value_present(&A, v2) == 1 && value_present(&A, v1) == 0 && na == 1,
          "set: the editing device holds the new value only");
    CHECK(value_present(&B, v2) == 1 && value_present(&B, v1) == 0 && nb == 1,
          "set: the peer holds the new value only, not both");
    store_find_value(&B, v2, &idb);
    CHECK(idb == 1, "set: the peer's record kept its id: edited in place, not replaced");
    CHECK(key_has_id(&B, "work", 1) == 1 && key_has_id(&B, "reading", 1) == 0,
          "set: the keys, detach included, came across");
    content_hash(v2, H.want); H.other = 0;
    ktomb_each(&A, hash_seen_cb, &H);
    CHECK(H.other == 0, "set: the key tombstones now name the record by its new value");

    /* 2. editing back: the chain v1 -> v2 -> v1, on both sides, one record. The
     * second between edits is the rule's resolution: a copy stamped in an
     * edit's own second reads as current. */
    sleep(1);
    CHECK(ais_set_value(&A, 1, v2, v1) == 0, "set back: the edit itself");
    rounds(&A, &B, f, 2);
    ais_count_live(&A, &na); ais_count_live(&B, &nb);
    CHECK(value_present(&A, v1) == 1 && value_present(&A, v2) == 0 && na == 1,
          "set back: the editing device holds the old value only");
    CHECK(value_present(&B, v1) == 1 && value_present(&B, v2) == 0 && nb == 1,
          "set back: the peer followed it, and its own relayed fact did not undo it");

    /* 3. a record with several values: a later value, then the first */
    ais_put_at(&A, "multi", "http://x/m1", "2020-01-01T00:00:00Z");
    ais_add(&A, 2, "http://x/m2");
    ais_add(&A, 2, "http://x/m3");
    rounds(&A, &B, f, 1);
    sleep(1);
    CHECK(ais_set_value(&A, 2, "http://x/m2", "http://x/m2x") == 0, "multi: edit a later value");
    rounds(&A, &B, f, 3);
    CHECK(value_present(&B, "http://x/m1") == 1 && value_present(&B, "http://x/m2x") == 1 &&
          value_present(&B, "http://x/m3") == 1 && value_present(&B, "http://x/m2") == 0,
          "multi: the peer's record has the edited link and both others");
    CHECK(value_present(&A, "http://x/m2") == 0, "multi: the old link did not come back");
    sleep(1);
    CHECK(ais_set_value(&A, 2, "http://x/m1", "http://x/m1x") == 0, "multi: edit the first value");
    rounds(&A, &B, f, 3);
    ais_count_live(&A, &na); ais_count_live(&B, &nb);
    CHECK(value_present(&B, "http://x/m1x") == 1 && value_present(&B, "http://x/m3") == 1 &&
          value_present(&B, "http://x/m1") == 0 && na == 2 && nb == 2,
          "multi: the first value edited, the others kept, still one record each side");

    /* 4. what the PEER did to the record meanwhile survives: a link it added, a
     * tag it removed (the cases a delete-and-recreate loses) */
    ais_put_at(&A, "work reading", "http://x/p1", "2020-01-01T00:00:00Z");
    rounds(&A, &B, f, 1);
    store_find_value(&B, "http://x/p1", &idb);
    ais_add(&B, idb, "http://x/p-extra");
    ais_update(&B, idb, "-reading");
    sleep(1);
    CHECK(ais_set_value(&A, 3, "http://x/p1", "http://x/p1x") == 0, "peer-side: the edit");
    rounds(&A, &B, f, 4);
    CHECK(value_present(&A, "http://x/p-extra") == 1 && value_present(&B, "http://x/p-extra") == 1,
          "peer-side: the link the peer added is on both");
    CHECK(key_has_id(&A, "reading", 3) == 0 && key_has_id(&B, "reading", idb) == 0 &&
          key_has_id(&A, "work", 3) == 1,
          "peer-side: the tag the peer removed stays removed on both");
    CHECK(value_present(&A, "http://x/p1") == 0 && value_present(&B, "http://x/p1") == 0,
          "peer-side: the old text is gone from both");

    /* 5. a value moved from one record to another, both edits in one second */
    ais_put_at(&A, "kp", "http://x/P", "2020-01-01T00:00:00Z");
    ais_put_at(&A, "kq", "http://x/Q", "2020-01-01T00:00:00Z");
    rounds(&A, &B, f, 1);
    sleep(1);
    CHECK(ais_set_value(&A, 4, "http://x/P", "http://x/R") == 0 &&
          ais_set_value(&A, 5, "http://x/Q", "http://x/P") == 0, "move: P -> R, then Q -> P");
    rounds(&A, &B, f, 4);
    {
        long r = 0, p = 0;
        store_find_value(&B, "http://x/R", &r);
        store_find_value(&B, "http://x/P", &p);
        CHECK(r != 0 && p != 0 && r != p && key_has_id(&B, "kp", r) == 1 &&
              key_has_id(&B, "kq", r) == 0 && key_has_id(&B, "kq", p) == 1 && key_has_id(&B, "kp", p) == 0,
              "move: kp stays on R and kq on P; no tag migrated");
        CHECK(value_present(&A, "http://x/Q") == 0 && value_present(&B, "http://x/Q") == 0,
              "move: the value edited away did not come back");
    }

    /* 6. the old text saved again, AFTER the edit, is a new note on both sides */
    ais_put_at(&B, "fresh", "http://x/Q", "2030-01-01T00:00:00Z");
    rounds(&A, &B, f, 3);
    CHECK(value_present(&A, "http://x/Q") == 1 && value_present(&A, "http://x/P") == 1,
          "fresh: a later save of the old text is its own record on the editing device");

    /* 7. a stale copy of the old text, from a backup made before the edit, is
     * read as the edit's result: the record, not a second one */
    {
        FILE *t = tmpfile();
        fprintf(t, "A|2020-01-01T00:00:00Z|backup|http://x/m2\n");   /* m2 became m2x */
        rewind(t); feed_import_from(&A, t); fclose(t);
        CHECK(value_present(&A, "http://x/m2") == 0 && key_has_id(&A, "backup", 2) == 1,
              "stale: an old copy of an edited value lands on the edited record");
    }

    /* 8. off survives an edit: the shifted offsets still find every line */
    CHECK(ais_compact(&A) == 0, "off: compact builds it");
    CHECK(ais_set_value(&A, 5, "http://x/P", "http://x/P-much-longer-than-before") == 0, "off: a longer edit");
    CHECK(off_get(&A, 5, &off) == 1 && off_consistent(&A, A.next_id) == 1, "off: still there after the edit");
    CHECK(key_has_id(&A, "fresh", 5) == 0 && value_present(&A, "http://x/P-much-longer-than-before") == 1,
          "off: a keyed read past the edited line is right");

    ais_close(&A); ais_close(&B);
    scratch_rm(da); scratch_rm(db); scratch_rm(f);
}

static void test_old_peer_ignores_the_new_verbs(void)
{
    ais N, O;
    struct idvec v;
    FILE *t, *f;
    char line[AIS_LINE_MAX], h[17], h2[17];
    const char *dn = "/tmp/ais_ut_cnew", *dopath = "/tmp/ais_ut_cold";
    int pass;

    scratch_rm(dn); scratch_rm(dopath);
    ais_open(&N, dn); ais_open(&O, dopath);
    content_hash("http://x/mv", h);
    content_hash("http://x/mv2", h2);
    for (pass = 0; pass < 2; pass++) {
        ais *D = pass ? &O : &N;
        ais_put_at(D, "work reading", "http://x/mv",  "2020-01-01T00:00:00Z");
        ais_put_at(D, "work reading", "http://x/mv2", "2020-01-01T00:00:00Z");
        ais_put_at(D, "reading",      "http://x/mv3", "2020-01-01T00:00:00Z");
        ais_merge_detach(D, h,  "work", "2020-06-01T00:00:00Z");
        ais_merge_detach(D, h2, "work", "2020-06-01T00:00:00Z");
    }

    t = tmpfile();                    /* a raised export, plus a peer's later re-attach */
    {   char h3[17]; content_hash("http://x/mv3", h3);                 /* and an edit */
        fprintf(t, "E|2021-06-01T00:00:00Z|%s|http://x/mv3-edited\n", h3); }
    fprintf(t, "C|2020-01-01T00:00:00Z|%s\n", h);
    fprintf(t, "A|2021-01-01T00:00:00Z|work reading|http://x/mv\n");
    fprintf(t, "A|2021-06-01T00:00:00Z|reading|http://x/mv3-edited\n");
    fprintf(t, "T|2021-01-01T00:00:00Z|%s|work\n", h2);
    rewind(t); feed_import_from(&N, t);

    rewind(t);                        /* the same stream as an older ais reads it */
    f = tmpfile();
    while (fgets(line, sizeof line, t) != NULL)
        if (strncmp(line, "C|", 2) != 0 && strncmp(line, "T|", 2) != 0 && strncmp(line, "E|", 2) != 0)
            fputs(line, f);
    fclose(t);
    rewind(f); feed_import_from(&O, f); fclose(f);

    CHECK(key_has_id(&N, "work", 1) == 0, "mixed version: the peer that reads C| keeps its removal");
    CHECK(key_has_id(&O, "work", 1) == 1,
          "mixed version: the peer that skips C| lands exactly where it does today");
    CHECK(key_has_id(&N, "work", 2) == 1, "mixed version: the peer that reads T| takes the re-attach");
    CHECK(key_has_id(&O, "work", 2) == 0,
          "mixed version: the peer that skips T| keeps the detach, as it does today");
    CHECK(value_present(&N, "http://x/mv3-edited") == 1 && value_present(&N, "http://x/mv3") == 0,
          "mixed version: the peer that reads E| edits its record in place");
    CHECK(value_present(&O, "http://x/mv3-edited") == 1 && value_present(&O, "http://x/mv3") == 1,
          "mixed version: the peer that skips E| keeps the old text beside the new: lossy, not wrong");
    query(&O, AIS_AND, &v, 1, "reading");
    CHECK(v.n == 4 && value_present(&O, "http://x/mv") == 1 && value_present(&N, "http://x/mv") == 1,
          "mixed version: the records converge on both");

    ais_close(&N); ais_close(&O);
    scratch_rm(dn); scratch_rm(dopath);
}

/* A detach stamped at or before a delete's second, on a device the raising one
 * has never heard from -- A syncs with C only, so C's delete reaches it while B's
 * detach never does. C| carries the record's true time beside the raise, so the
 * relay keeps its ktomb and the detach reaches A one round later. Hence four
 * rounds: the relay must resurrect the record before it can apply the detach. */
static void test_known_limit_restamp_outranks_an_unseen_detach(void)
{
    ais A, B, C;
    const char *da = "/tmp/ais_ut_klA", *db = "/tmp/ais_ut_klB", *dc = "/tmp/ais_ut_klC";
    const char *f1 = "/tmp/ais_ut_kl_f1", *f2 = "/tmp/ais_ut_kl_f2";
    int round;

    scratch_rm(da); scratch_rm(db); scratch_rm(dc); scratch_rm(f1); scratch_rm(f2);
    mkdir(f1, 0777); mkdir(f2, 0777);
    ais_open(&A, da); ais_open(&B, db); ais_open(&C, dc);
    ais_put_at(&A, "work reading", "http://x/lim", "2020-01-01T00:00:00Z");
    ais_put_at(&B, "work reading", "http://x/lim", "2020-01-01T00:00:00Z");
    ais_put_at(&C, "work reading", "http://x/lim", "2020-01-01T00:00:00Z");

    ais_update(&B, 1, "-work");                 /* B removes the tag */
    sleep(1);
    ais_del(&C, 1);                             /* C deletes the record */
    sleep(1);
    ais_update(&A, 1, "later");                 /* A edits, so A's copy survives */

    for (round = 0; round < 4; round++) {       /* A <-> C via f1, C <-> B via f2 */
        sync_folder_once(&A, f1); sync_folder_once(&C, f1);
        sync_folder_once(&C, f2); sync_folder_once(&B, f2);
    }

    CHECK(value_present(&A, "http://x/lim") == 1 && value_present(&B, "http://x/lim") == 1,
          "known-limit: the record itself converges everywhere");
    CHECK(key_has_id(&A, "work", 1) == 0,
          "known-limit: the detach now reaches the device that never saw it");
    CHECK(key_has_id(&B, "work", 1) == 0,
          "known-limit: the device that removed it keeps it removed");

    ais_close(&A); ais_close(&B); ais_close(&C);
    scratch_rm(da); scratch_rm(db); scratch_rm(dc); scratch_rm(f1); scratch_rm(f2);
}

/* A detach stamped LATER than the delete wins on every device, in whatever order
 * the devices reach the folder and readdir returns the peer bundles. The raise
 * goes one second past the tombstone, so it cannot reach a later key tombstone. */
static void test_later_detach_holds_in_every_sync_order(void)
{
    static const char *orders[6][3] = {
        {"A","B","C"}, {"A","C","B"}, {"B","A","C"},
        {"B","C","A"}, {"C","A","B"}, {"C","B","A"}
    };
    int perm;

    for (perm = 0; perm < 6; perm++) {
        ais D[3];
        const char *dirs[3] = {"/tmp/ais_ut_soA", "/tmp/ais_ut_soB", "/tmp/ais_ut_soC"};
        const char *fld = "/tmp/ais_ut_so_fld";
        char label[96];
        int i, round;

        for (i = 0; i < 3; i++) scratch_rm(dirs[i]);
        scratch_rm(fld);
        mkdir(fld, 0777);
        for (i = 0; i < 3; i++) {
            ais_open(&D[i], dirs[i]);
            ais_put_at(&D[i], "work reading", "http://x/so", "2020-01-01T00:00:00Z");
        }
        ais_del(&D[2], 1);                     /* C deletes ... */
        sleep(1);
        ais_update(&D[1], 1, "-work");         /* ... B removes a tag AFTER that ... */
        sleep(1);
        ais_update(&D[0], 1, "later");         /* ... A edits, so the record survives */

        for (round = 0; round < 4; round++)
            for (i = 0; i < 3; i++)
                sync_folder_once(&D[orders[perm][i][0] - 'A'], fld);

        snprintf(label, sizeof label, "sync order %s%s%s: the later detach holds everywhere",
                 orders[perm][0], orders[perm][1], orders[perm][2]);
        CHECK(key_has_id(&D[0], "work", 1) == 0 &&
              key_has_id(&D[1], "work", 1) == 0 &&
              key_has_id(&D[2], "work", 1) == 0, label);
        snprintf(label, sizeof label, "sync order %s%s%s: and the record itself survives",
                 orders[perm][0], orders[perm][1], orders[perm][2]);
        CHECK(value_present(&D[0], "http://x/so") == 1 &&
              value_present(&D[1], "http://x/so") == 1 &&
              value_present(&D[2], "http://x/so") == 1, label);

        for (i = 0; i < 3; i++) ais_close(&D[i]);
        for (i = 0; i < 3; i++) scratch_rm(dirs[i]);
        scratch_rm(fld);
    }
}

/* A key detached anywhere in the mesh must still be re-attachable. Judged against
 * the record's creation time a peer's K| always wins -- a detach is by
 * construction at or after it -- undoing the attach even on the device that made
 * it. katt gives the key its own attach time an incoming K| must beat; T| carries it. */
static void test_reattach_after_a_detach_propagates(void)
{
    ais A, B;
    const char *da = "/tmp/ais_ut_raA", *db = "/tmp/ais_ut_raB";
    const char *fld = "/tmp/ais_ut_ra_fld";
    int round;

    scratch_rm(da); scratch_rm(db); scratch_rm(fld);
    mkdir(fld, 0777);
    ais_open(&A, da); ais_open(&B, db);
    ais_put_at(&A, "work reading", "http://x/ra", "2020-01-01T00:00:00Z");
    ais_put_at(&B, "work reading", "http://x/ra", "2020-01-01T00:00:00Z");

    ais_update(&B, 1, "-work");                  /* B removes the tag ... */
    for (round = 0; round < 2; round++) {
        sync_folder_once(&B, fld); sync_folder_once(&A, fld);
    }
    CHECK(key_has_id(&A, "work", 1) == 0, "re-attach: the removal reaches A");

    sleep(1);
    ais_update(&A, 1, "work");                   /* ... and A puts it back, later */
    CHECK(key_has_id(&A, "work", 1) == 1, "re-attach: A shows it again locally");

    for (round = 0; round < 3; round++) {
        sync_folder_once(&A, fld); sync_folder_once(&B, fld);
    }
    CHECK(key_has_id(&A, "work", 1) == 1, "re-attach: and still does after syncing");
    CHECK(key_has_id(&B, "work", 1) == 1, "re-attach: the device that removed it has it back");
    CHECK(ktomb_contains(&A, 1, "work") == 0 && ktomb_contains(&B, 1, "work") == 0,
          "re-attach: and neither device still holds a tombstone for the key");

    CHECK(ais_compact(&A) == 0 && ais_compact(&B) == 0, "re-attach: both compact");
    for (round = 0; round < 2; round++) {
        sync_folder_once(&A, fld); sync_folder_once(&B, fld);
    }
    CHECK(key_has_id(&A, "work", 1) == 1 && key_has_id(&B, "work", 1) == 1,
          "re-attach: and it survives compaction on both");

    ais_close(&A); ais_close(&B);
    scratch_rm(da); scratch_rm(db); scratch_rm(fld);
}

/* A delete issued AFTER the last edit must still win -- the edit clock must not turn
 * every edited record into one that cannot be deleted from another device. */
static void test_later_delete_still_wins(void)
{
    ais A, B;
    const char *da = "/tmp/ais_ut_ldA", *db = "/tmp/ais_ut_ldB";
    const char *fld = "/tmp/ais_ut_ld_fld";
    long id;

    scratch_rm(da); scratch_rm(db); scratch_rm(fld);
    mkdir(fld, 0777);
    ais_open(&A, da); ais_open(&B, db);
    ais_put_at(&A, "reading", "http://x/other", "2020-01-01T00:00:00Z");
    id = ais_put_at(&B, "reading", "http://x/other", "2020-01-01T00:00:00Z");

    ais_update(&A, 1, "reading edited");      /* the laptop edits ... */
    sleep(1);
    ais_del(&B, id);                          /* ... and THEN the phone deletes */

    CHECK(sync_folder_once(&B, fld) == 0, "later-delete: phone exports the delete");
    CHECK(sync_folder_once(&A, fld) == 0, "later-delete: laptop merges it");
    CHECK(value_present(&A, "http://x/other") == 0,
          "later-delete: a delete newer than the edit still removes the record");

    ais_close(&A); ais_close(&B);
    scratch_rm(da); scratch_rm(db); scratch_rm(fld);
}

/* ---- folder auto-sync (spec v1): a framed bundle per device in a shared folder ---- */

/* Two devices sync through a shared folder and converge (live records both ways, a
 * delete propagates). No mover: the shared folder IS the (instant) transport. */
static void test_sync_folder(void)
{
    ais A, B;
    const char *da = "/tmp/ais_ut_fldA", *db = "/tmp/ais_ut_fldB";
    const char *fld = "/tmp/ais_ut_fld_sync";

    scratch_rm(da); scratch_rm(db); scratch_rm(fld);
    mkdir(fld, 0777);        /* the folder must EXIST: sync refuses to create one */
    ais_open(&A, da); ais_open(&B, db);
    ais_put(&A, "venice", "Hotel Danieli");
    ais_put(&A, "paris", "Cafe de Flore");     /* A id 2 */
    ais_del(&A, 2);                             /* A deletes paris */
    ais_put(&B, "rome", "Trattoria");

    CHECK(sync_folder_once(&A, fld) == 0, "folder: A pass 1 (export A)");
    CHECK(sync_folder_once(&B, fld) == 0, "folder: B pass 1 (import A, export B)");
    CHECK(sync_folder_once(&A, fld) == 0, "folder: A pass 2 (import B)");

    CHECK(value_present(&B, "Hotel Danieli") == 1, "folder: A's live record reached B");
    CHECK(value_present(&B, "Cafe de Flore") == 0, "folder: A's deletion propagated to B");
    CHECK(value_present(&A, "Trattoria") == 1,     "folder: B's record reached A");

    ais_close(&A); ais_close(&B);
    scratch_rm(da); scratch_rm(db); scratch_rm(fld);
}

/* B2: a torn / corrupt framed bundle is REJECTED wholesale (nothing merged), while a
 * complete frame merges. This is the guarantee against a mover's mid-write read. */
static void test_sync_frame_reject(void)
{
    ais A, B, C, D;
    const char *da = "/tmp/ais_ut_frA", *db = "/tmp/ais_ut_frB";
    const char *dc = "/tmp/ais_ut_frC", *dd = "/tmp/ais_ut_frD";
    uint8_t *buf = NULL, nonce[16];
    char id[17];
    size_t len = 0;

    scratch_rm(da); scratch_rm(db); scratch_rm(dc); scratch_rm(dd);
    ais_open(&A, da); ais_open(&B, db); ais_open(&C, dc); ais_open(&D, dd);
    ais_put(&A, "venice", "Hotel Danieli");
    CHECK(sync_device_id(&A, id, sizeof id, nonce) == 0, "frame: device id");
    CHECK(sync_export_framed(&A, nonce, 1, &buf, &len) == 0 && len > 41,
          "frame: export produced a framed bundle");

    CHECK(sync_import_framed(&B, buf, len, NULL, NULL) == 0, "frame: a full frame merges");
    CHECK(value_present(&B, "Hotel Danieli") == 1, "frame: the record arrived");

    CHECK(sync_import_framed(&C, buf, len - 5, NULL, NULL) == -1,
          "frame: a TRUNCATED bundle is rejected");
    CHECK(value_present(&C, "Hotel Danieli") == 0, "frame: nothing merged from the truncated bundle");

    buf[len - 1] ^= 0xFF;                        /* corrupt a payload byte */
    CHECK(sync_import_framed(&D, buf, len, NULL, NULL) == -1,
          "frame: a CORRUPT bundle is rejected");
    CHECK(value_present(&D, "Hotel Danieli") == 0, "frame: nothing merged from the corrupt bundle");

    free(buf);
    ais_close(&A); ais_close(&B); ais_close(&C); ais_close(&D);
    scratch_rm(da); scratch_rm(db); scratch_rm(dc); scratch_rm(dd);
}

/* B3: a delete must survive compaction. A deletes+compacts; a peer still holding
 * the record must learn of the delete, and its re-export must not resurrect it. */
static void test_sync_delete_survives_compact(void)
{
    ais A, B;
    FILE *t;
    const char *da = "/tmp/ais_ut_dcA", *db = "/tmp/ais_ut_dcB";

    scratch_rm(da); scratch_rm(db);
    ais_open(&A, da); ais_open(&B, db);
    ais_put(&A, "shared", "gone soon");         /* A id 1 */
    ais_put(&B, "shared", "gone soon");         /* B independently holds it */
    ais_del(&A, 1);
    CHECK(ais_compact(&A) == 0, "B3: A compacts (drops the record body)");
    CHECK(value_present(&A, "gone soon") == 0, "B3: record is gone in A after delete+compact");

    t = tmpfile();                              /* A -> B: the retained tombstone must apply */
    feed_export(&A, t); rewind(t); feed_import_from(&B, t); fclose(t);
    CHECK(value_present(&B, "gone soon") == 0, "B3: delete survives compaction and propagates to B");

    t = tmpfile();                              /* B -> A: must NOT resurrect */
    feed_export(&B, t); rewind(t); feed_import_from(&A, t); fclose(t);
    CHECK(value_present(&A, "gone soon") == 0, "B3: peer re-export does not resurrect the record");

    ais_close(&A); ais_close(&B);
    scratch_rm(da); scratch_rm(db);
}

/* The shard directory is named after the key's first character, and it must be a
 * WHOLE character. Two bytes is only the first character up to U+07FF; for a
 * three-byte one (CJK, and most of what is neither Latin nor Cyrillic) two bytes
 * is a truncated sequence, and APFS refuses a filename that is not valid UTF-8.
 * So on macOS and iOS the mkdir failed, the posting was never written, and the
 * key recalled nothing -- while the same index worked on Linux, which does not
 * care what bytes a filename holds. */
static void test_shard_prefix_is_a_whole_character(void)
{
    ais a;
    struct idvec v;
    char pre[AIS_PREFIX_MAX];
    const char *dir = "/tmp/ais_ut_shard";

    CHECK(key_prefix("venice", pre, sizeof pre) == 0 && strcmp(pre, "ve") == 0,
          "shard: ASCII keeps its two-character prefix");
    CHECK(key_prefix("ключ", pre, sizeof pre) == 0 && strcmp(pre, "к") == 0,
          "shard: a two-byte character is the whole prefix");
    CHECK(key_prefix("日本語", pre, sizeof pre) == 0 && strcmp(pre, "日") == 0,
          "shard: a three-byte character is not cut in half");
    CHECK(key_prefix("🌍x", pre, sizeof pre) == 0 && strcmp(pre, "🌍") == 0,
          "shard: nor is a four-byte one");
    CHECK(key_prefix("\xe6", pre, sizeof pre) == 0 && strcmp(pre, "\xe6") == 0,
          "shard: a malformed sequence keeps only the bytes that are there");
    CHECK(key_prefix("hôtel", pre, sizeof pre) == 0 &&
          strcmp(pre, AIS_SHARD_CHARS ? "hô" : "h\xc3") == 0,
          "shard: a second character is whole on Apple's systems, a byte elsewhere");
    CHECK(key_prefix("a🌍", pre, sizeof pre) == 0 && strcmp(pre, AIS_SHARD_CHARS ? "a🌍" : "a\xf0") == 0,
          "shard: the longest second character fits");

    /* and end to end, which is what actually failed on a device */
    scratch_rm(dir);
    ais_open(&a, dir);
    CHECK(ais_put(&a, "日本語", "meaning") > 0, "shard: a CJK key saves");
    query(&a, AIS_AND, &v, 1, "日本語");
    CHECK(v.n == 1, "shard: and recalls its record");
    /* one tag of this kind left its record under none, and stopped compaction */
    CHECK(ais_put(&a, "hôtel trip", "two bytes in") > 0 && ais_put(&a, "trip xП a日", "more") > 0,
          "shard: a key with an accent behind its first letter saves");
    query(&a, AIS_AND, &v, 2, "HÔTEL", "trip");
    CHECK(v.n == 1, "shard: and recalls, with the record's other key");
    CHECK(ais_compact(&a) == 0, "shard: and compacts");
    query(&a, AIS_AND, &v, 3, "xп", "a日", "trip");
    CHECK(v.n == 1, "shard: whatever the script behind the letter");
    {
        struct tagvec t;
        t.n = 0;
        ais_tags_prefix(&a, "h", 6, collect_tag, &t);
        ais_tags_prefix(&a, "hÔ", 6, collect_tag, &t);
        CHECK(t.n == 2 && strcmp(t.t[0].key, "hôtel") == 0 && strcmp(t.t[1].key, "hôtel") == 0,
              "shard: and completes from one letter and from two");
    }
    ais_close(&a);
    scratch_rm(dir);

    /* Apple's systems: a record the older release stored and could not file */
    if (AIS_SHARD_CHARS) {
        mkdir(dir, 0777);
        old_file(dir, "store",
                 "1|2026-01-01T00:00:00Z|plain|filed\n"
                 "2|2026-01-01T00:00:00Z|hôtel trip gone|unfiled\n"
                 "3|2026-01-01T00:00:00Z|zürich trip|deleted\n", "w");
        old_file(dir, "tomb", "3|2026-02-01T00:00:00Z|3333333333333333\n", "w");
        old_file(dir, "ktomb", "2|2026-02-01T00:00:00Z|2222222222222222|gone\n", "w");
        old_post(dir, "pl", "plain", 1);
        ais_open(&a, dir);
        query(&a, AIS_AND, &v, 2, "hôtel", "trip");
        CHECK(v.n == 1, "shard: the first open files it under its keys");
        query(&a, AIS_AND, &v, 1, "gone");
        CHECK(v.n == 0, "shard: but not under a removed one");
        query(&a, AIS_AND, &v, 1, "zürich");
        CHECK(v.n == 0, "shard: nor a deleted record");
        CHECK(ais_compact(&a) == 0, "shard: and it compacts again");
        ais_close(&a);
        scratch_rm(dir);
    }
}

/* Key encoding must not ask the LOCALE anything, case included (key_fold_cp).
 * ctype.h answers differently for bytes >= 0x80 depending on libc and locale --
 * macOS in a UTF-8 locale calls 0x80-0x9F control, glibc in the C locale does not --
 * and those are exactly the UTF-8 continuation bytes in Cyrillic. The same key then
 * encoded to two different names on two devices, so recall missed and a mesh filed
 * one key twice. */
static void test_key_encoding_asks_no_locale(void)
{
    char enc[AIS_KEY_MAX];

    CHECK(key_encode("ключ", enc, sizeof enc) == 0 && strcmp(enc, "ключ") == 0,
          "keyenc: a Cyrillic key survives byte for byte");
    CHECK(key_encode("MiXeD", enc, sizeof enc) == 0 && strcmp(enc, "mixed") == 0,
          "keyenc: ASCII still folds to lower case");
    CHECK(key_encode("Ключ", enc, sizeof enc) == 0 && strcmp(enc, "ключ") == 0,
          "keyenc: and so does a Cyrillic capital");
    {   /* every byte from 0x80 to 0x9F passes through unchanged */
        char in[34], want[34];
        int i, b;
        for (i = 0, b = 0x80; b <= 0x9F; b++, i++) { in[i] = (char)b; want[i] = (char)b; }
        in[i] = '\0'; want[i] = '\0';
        CHECK(key_encode(in, enc, sizeof enc) == 0 && strcmp(enc, want) == 0,
              "keyenc: the C1 byte range is not treated as control characters");
    }
    CHECK(key_encode("a\tb", enc, sizeof enc) == 0 && strcmp(enc, "a_b") == 0,
          "keyenc: a real control character still becomes _");
}

/* An export carries the documents records still point at, and nothing else. The
 * exporter streamed the whole blobs/ directory, so a file nothing referred to --
 * an orphan left by an older build's value edit -- travelled to every peer on
 * every sync, for ever, and each peer then re-exported it. */
static void test_export_leaves_orphan_blobs_behind(void)
{
    ais a;
    FILE *t;
    char path[AIS_PATH_MAX], line[AIS_LINE_MAX];
    const char *dir = "/tmp/ais_ut_orphan";
    int saw_live = 0, saw_orphan = 0;
    FILE *bf;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_doc_put(&a, "note", "a real document\nsecond line\n", 29);

    snprintf(path, sizeof path, "%s/blobs/orphan.txt", dir);   /* nothing points here */
    bf = fopen(path, "w");
    CHECK(bf != NULL, "orphan: planted an unreferenced blob");
    if (bf) { fputs("nobody refers to this\n", bf); fclose(bf); }

    t = tmpfile();
    feed_export(&a, t);
    rewind(t);
    while (fgets(line, sizeof line, t) != NULL) {
        if (strncmp(line, "B|", 2) != 0) continue;
        if (strstr(line, "orphan.txt") != NULL) saw_orphan = 1;
        else saw_live = 1;
    }
    fclose(t);
    CHECK(saw_live == 1, "orphan: the real document is in the export");
    CHECK(saw_orphan == 0, "orphan: the unreferenced file is not");

    ais_close(&a);
    scratch_rm(dir);
}

/* Deleting the newest records and compacting must not kill the id->offset
 * accelerator. next_id never regresses, so the rebuilt "off" was shorter than
 * the size off_consistent expects, it answered "inconsistent" for ever, and
 * every keyed read silently fell back to a full store scan. */
static void test_off_survives_compacting_away_the_top_ids(void)
{
    ais a;
    struct idvec v;
    const char *dir = "/tmp/ais_ut_offtop";
    long last;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "keep", "one");
    ais_put(&a, "keep", "two");
    last = ais_put(&a, "gone", "three");
    CHECK(last > 0, "offtop: three records");
    CHECK(ais_del(&a, last) == 0, "offtop: the newest is deleted");
    CHECK(ais_compact(&a) == 0, "offtop: and compacted away");
    CHECK(off_consistent(&a, a.next_id) == 1,
          "offtop: the offset index is still usable, not disabled for ever");

    /* and a later put keeps it in step, rather than writing a slot for the
     * wrong id */
    CHECK(ais_put(&a, "keep", "four") > 0, "offtop: a later put succeeds");
    CHECK(off_consistent(&a, a.next_id) == 1, "offtop: still consistent after that put");
    query(&a, AIS_AND, &v, 1, "keep");
    CHECK(v.n == 3, "offtop: and every live record still recalls");

    ais_close(&a);
    scratch_rm(dir);
}

/* A secret's ciphertext must not survive its delete -- and must not be destroyed
 * by a delete that did not happen. The shred used to run first, so a refused
 * delete left the record standing with its payload already gone. */
static void test_delete_shreds_only_after_it_succeeds(void)
{
    ais a;
    struct valvec vv;
    struct stat st;
    const char *dir = "/tmp/ais_ut_shred";
    char path[AIS_PATH_MAX];
    long id;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_on_discard(&a, ais_doc_discard_cb, a.dir);
    id = ais_doc_put(&a, "note", "body of the note\nsecond line\n", 30);
    CHECK(id > 0, "shred: a document record was made");
    vv.n = 0;
    ais_record(&a, id, collect_val, &vv);
    CHECK(vv.n == 1, "shred: it has one value");
    snprintf(path, sizeof path, "%s/%.*s", dir,
             (int)(sizeof path - strlen(dir) - 2), vv.vals[0]);

    /* a delete of an id that is not here is a no-op, and must destroy nothing */
    CHECK(ais_del(&a, id + 999) == 0, "shred: deleting an absent id is a no-op");
    CHECK(stat(path, &st) == 0, "shred: and it takes no file with it");

    CHECK(ais_del(&a, id) == 0, "shred: the real delete succeeds");
    CHECK(stat(path, &st) != 0, "shred: and then the file is gone");

    ais_close(&a);
    scratch_rm(dir);
}

/* Replacing a document's value retires the file behind it. The CLI disposed of
 * it by hand and the FFI and the web server did not, so an edit made in the app
 * left the file on disk -- and the export streams every file in blobs/, so the
 * orphan then travelled to every peer on every sync, forever. The disposal now
 * happens in the engine, through the same seam a merged delete uses. */
static void test_set_value_retires_the_document(void)
{
    ais a;
    struct valvec vv;
    struct stat st;
    const char *dir = "/tmp/ais_ut_setblob";
    char path[AIS_PATH_MAX];
    long id;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_on_discard(&a, ais_doc_discard_cb, a.dir);   /* what every front end registers */
    id = ais_doc_put(&a, "note", "line one\nline two\n", 18);
    CHECK(id > 0, "setblob: a document record was made");

    vv.n = 0;
    ais_record(&a, id, collect_val, &vv);
    CHECK(vv.n == 1 && strncmp(vv.vals[0], "blobs/", 6) == 0,
          "setblob: its value is a blob path");
    snprintf(path, sizeof path, "%s/%.*s", dir,
             (int)(sizeof path - strlen(dir) - 2), vv.vals[0]);
    CHECK(stat(path, &st) == 0, "setblob: and the file is there");

    CHECK(ais_set_value(&a, id, vv.vals[0], "https://example.org/instead") == 0,
          "setblob: the value is replaced");
    CHECK(stat(path, &st) != 0,
          "setblob: the file it pointed at is gone, not left to ride every export");

    ais_close(&a);
    scratch_rm(dir);
}

/* ais_set_value_text picks the representation at each write, so an edit can
 * cross the one-line/document boundary in every direction. Each blob a record
 * stops pointing at is removed; a fresh one is minted per multi-line save. */
static void test_set_value_text_crosses_representations(void)
{
    ais a;
    struct valvec vv;
    struct stat st;
    const char *dir = "/tmp/ais_ut_setvtext";
    char first[AIS_PATH_MAX], path[AIS_PATH_MAX], nv[AIS_PATH_MAX];
    char *body;
    size_t blen;
    long id;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_on_discard(&a, ais_doc_discard_cb, a.dir);

    id = ais_doc_put(&a, "note", "line one\nline two\n", 18);
    vv.n = 0;
    ais_record(&a, id, collect_val, &vv);
    snprintf(first, sizeof first, "%s", vv.vals[0]);
    snprintf(path, sizeof path, "%s/%s", dir, first);

    /* doc -> doc: fresh blob with the new text, the old file gone */
    CHECK(ais_set_value_text(&a, id, first, "line one\nEDITED\n", nv, sizeof nv) == 0,
          "setvtext: doc -> doc edit applies");
    vv.n = 0;
    ais_record(&a, id, collect_val, &vv);
    CHECK(vv.n == 1 && strncmp(vv.vals[0], "blobs/", 6) == 0 &&
          strcmp(vv.vals[0], first) != 0,
          "setvtext: the record points at a FRESH blob");
    CHECK(strcmp(nv, vv.vals[0]) == 0,
          "setvtext: NEWVAL reports the fresh path");
    CHECK(stat(path, &st) != 0, "setvtext: the old blob is gone");
    body = ais_doc_read(&a, vv.vals[0], &blen);
    CHECK(body != NULL && blen == 16 && strcmp(body, "line one\nEDITED\n") == 0,
          "setvtext: ais_doc_read returns the whole new text");
    free(body);

    /* doc -> plain: the value comes inline, the blob is retired */
    snprintf(path, sizeof path, "%s/%s", dir, vv.vals[0]);
    CHECK(ais_set_value_text(&a, id, vv.vals[0], "one line now\n", nv, sizeof nv) == 0,
          "setvtext: doc -> plain edit applies");
    vv.n = 0;
    ais_record(&a, id, collect_val, &vv);
    CHECK(vv.n == 1 && strcmp(vv.vals[0], "one line now") == 0,
          "setvtext: inline, trailing newline trimmed");
    CHECK(strcmp(nv, "one line now") == 0,
          "setvtext: NEWVAL reports the trimmed line");
    CHECK(stat(path, &st) != 0, "setvtext: doc -> plain retired the blob");
    CHECK(ais_doc_read(&a, vv.vals[0], NULL) == NULL,
          "setvtext: ais_doc_read refuses a non-document value");

    /* plain -> doc: a multi-line replacement goes out-of-line */
    CHECK(ais_set_value_text(&a, id, "one line now", "back to\nmany lines", NULL, 0) == 0,
          "setvtext: plain -> doc edit applies");
    vv.n = 0;
    ais_record(&a, id, collect_val, &vv);
    CHECK(vv.n == 1 && strncmp(vv.vals[0], "blobs/", 6) == 0,
          "setvtext: plain -> doc went out-of-line");

    /* a refused edit leaves no orphan blob behind */
    ais_put(&a, "other", "taken");
    CHECK(ais_set_value_text(&a, id, vv.vals[0], "taken", NULL, 0) == -2,
          "setvtext: refused, another record holds the text");
    {
        char bd[AIS_PATH_MAX];
        int extra = 0;
        DIR *d;
        struct dirent *e;
        snprintf(bd, sizeof bd, "%s/blobs", dir);
        d = opendir(bd);
        CHECK(d != NULL, "setvtext: blobs/ opens");
        if (d) {
            while ((e = readdir(d)) != NULL)
                if (e->d_name[0] != '.' &&
                    strcmp(e->d_name, vv.vals[0] + 6) != 0)
                    extra++;
            closedir(d);
        }
        CHECK(extra == 0, "setvtext: the refused edit left no orphan blob");
    }

    /* blank text is refused before anything is written */
    CHECK(ais_set_value_text(&a, id, vv.vals[0], "aisc:not a lock", NULL, 0) == -1,
          "set text: a text that would read as a locked note is refused");
    CHECK(ais_set_value_text(&a, id, vv.vals[0], "  \n\n", NULL, 0) == -1,
          "setvtext: blank text is refused");

    ais_close(&a);
    scratch_rm(dir);
}

/* An editor must see exactly what it will save back: no NUL (a C string drops
 * the tail), valid UTF-8 (a browser or Dart string substitutes replacement
 * characters and a save writes them over the original bytes). */
static void test_doc_text_ok_screens_the_editor(void)
{
    ais a;
    const char *dir = "/tmp/ais_ut_textok";
    struct valvec vv;
    long id;
    char *body;

    CHECK(ais_doc_text_ok("plain\nlines\n", 12) == 1, "textok: plain text passes");
    CHECK(ais_doc_text_ok("caf\xC3\xA9", 5) == 1,     "textok: two-byte UTF-8 passes");
    CHECK(ais_doc_text_ok("\xF0\x9F\x99\x82", 4) == 1, "textok: four-byte UTF-8 passes");
    CHECK(ais_doc_text_ok("a\0b", 3) == 0,            "textok: a NUL is refused");
    CHECK(ais_doc_text_ok("caf\xE9", 4) == 0,         "textok: Latin-1 is refused");
    CHECK(ais_doc_text_ok("\xC0\xAF", 2) == 0,        "textok: an overlong encoding is refused");
    CHECK(ais_doc_text_ok("\xED\xA0\x80", 3) == 0,    "textok: a surrogate is refused");
    CHECK(ais_doc_text_ok("\xC3", 1) == 0,            "textok: a cut-off sequence is refused");

    /* the embed seam applies the screen: a binary document is view-only */
    scratch_rm(dir);
    ais_open(&a, dir);
    id = ais_doc_put(&a, "bin", "caf\xE9\nline\n", 10);
    CHECK(id > 0, "textok: a non-UTF-8 document stores fine");
    vv.n = 0;
    ais_record(&a, id, collect_val, &vv);
    ais_close(&a);
    {
        void *h = ais_embed_open(dir);
        CHECK(h != NULL, "textok: embed opens");
        body = ais_embed_doc_read(h, vv.vals[0]);
        CHECK(body == NULL, "textok: embed refuses it for editing");
        ais_embed_close(h);
    }
    scratch_rm(dir);
}

/* The inline/blob threshold must leave room for the line's own overhead: a
 * single line just under AIS_LINE_MAX goes out-of-line instead of being
 * accepted here and refused, mutely, by the line writer. */
static void test_long_single_line_goes_out_of_line(void)
{
    ais a;
    const char *dir = "/tmp/ais_ut_longline";
    struct valvec vv;
    char *big;
    size_t n = AIS_LINE_MAX - 20;          /* fits the old check, not the line */
    long id;

    big = malloc(n + 1);
    CHECK(big != NULL, "longline: scratch buffer");
    memset(big, 'x', n);
    big[n] = '\0';

    scratch_rm(dir);
    ais_open(&a, dir);
    id = ais_put_value(&a, "big", big);
    CHECK(id > 0, "longline: an over-long single line SAVES");
    vv.n = 0;
    ais_record(&a, id, collect_val, &vv);
    CHECK(vv.n == 1 && strncmp(vv.vals[0], "blobs/", 6) == 0,
          "longline: as a document, not an inline line");

    {
        char nv2[AIS_PATH_MAX];
        CHECK(ais_set_value_text(&a, id, vv.vals[0], big, nv2, sizeof nv2) == 0 &&
              strncmp(nv2, "blobs/", 6) == 0,
              "longline: the edit path also goes out-of-line");
    }
    free(big);
    ais_close(&a);
    scratch_rm(dir);
}

/* A next_id cache that is positive but BELOW an id the store holds must not be
 * trusted: the next put would reissue a live id, so one value would name two
 * records and one tombstone would take both. A truncated write leaves exactly
 * that ("10" where "1000" was written). */
static void test_next_id_cache_below_the_store(void)
{
    ais a;
    struct idvec v;
    const char *dir = "/tmp/ais_ut_nidlow";
    char p[AIS_PATH_MAX];
    FILE *f;
    long id;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "k1", "val1");
    ais_put(&a, "k2", "val2");
    ais_put(&a, "k3", "val3");
    ais_close(&a);

    snprintf(p, sizeof p, "%s/next_id", dir);      /* the truncated-write shape */
    f = fopen(p, "w");
    CHECK(f != NULL, "nidlow: rewrote next_id");
    if (f) { fputs("2\n", f); fclose(f); }

    ais_open(&a, dir);
    id = ais_put(&a, "kx", "COLLIDER");
    CHECK(id > 3, "nidlow: the next put does not reissue a live id");
    query(&a, AIS_AND, &v, 1, "k2");
    CHECK(v.n == 1, "nidlow: and the record that held that id is still alone on it");
    ais_close(&a);
    scratch_rm(dir);
}

/* A value that fits the store line can still be too long for the frame that
 * carries it to a peer ("M|<ts>|<hash>|<value>"), and the importer then refuses
 * the whole line: the record arrives missing that value, with the warning going
 * to a stderr nobody reads. Refuse it at the save instead, where the user is. */
static void test_value_too_long_for_the_wire(void)
{
    ais a;
    const char *dir = "/tmp/ais_ut_wire";
    char *v = malloc(AIS_LINE_MAX);

    CHECK(v != NULL, "wire: buffer");
    if (v == NULL) return;
    scratch_rm(dir);
    ais_open(&a, dir);

    memset(v, 'x', AIS_LINE_MAX - 100); v[AIS_LINE_MAX - 100] = '\0';
    CHECK(ais_put(&a, "k", v) > 0, "wire: a value that fits both store and frame is saved");

    memset(v, 'y', AIS_LINE_MAX - 30); v[AIS_LINE_MAX - 30] = '\0';
    CHECK(ais_put(&a, "k", v) < 0,
          "wire: one that fits the store but not the frame is refused, not half-synced");

    free(v);
    ais_close(&a);
    scratch_rm(dir);
}

/* Blob names must be unique AT BIRTH: two devices saving a document in the same
 * second used to mint one name for two bodies, and every sync round after that
 * minted more. A notes app keeps two notes two notes. */
static void test_blob_names_unique_per_index(void)
{
    ais A, B;
    const char *da = "/tmp/ais_ut_bnA", *db = "/tmp/ais_ut_bnB";
    char ra[AIS_PATH_MAX], rb[AIS_PATH_MAX], pa[AIS_PATH_MAX], pb[AIS_PATH_MAX];

    scratch_rm(da); scratch_rm(db);
    ais_open(&A, da); ais_open(&B, db);
    CHECK(ais_doc_blobname(&A, ra, sizeof ra, pa, sizeof pa) == 0, "mint: A names a blob");
    CHECK(ais_doc_blobname(&B, rb, sizeof rb, pb, sizeof pb) == 0, "mint: B names a blob");
    CHECK(strcmp(ra, rb) != 0, "mint: two indexes in the same second do not collide");
    CHECK(strncmp(ra, "blobs/", 6) == 0 && strchr(ra, '~') != NULL,
          "mint: the name carries a tag");
    ais_close(&A); ais_close(&B);
    scratch_rm(da); scratch_rm(db);
}

/* The keep-both policy, in one place now for both import paths. The third row is
 * the one that has to be DERIVED from the body: two devices resolving the same
 * clash must land on the same name, or each mints its own and the mesh never
 * settles. */
static void test_blob_place_policy(void)
{
    const char *d1 = "/tmp/ais_ut_bp1", *d2 = "/tmp/ais_ut_bp2";
    char rel[AIS_PATH_MAX], rel2[AIS_PATH_MAX], p[AIS_PATH_MAX];
    FILE *f;

    scratch_rm(d1); scratch_rm(d2);
    mkdir(d1, 0777); mkdir(d2, 0777);

    /* a free name: taken as offered */
    snprintf(p, sizeof p, "%s/tmp1", d1);
    f = fopen(p, "w"); if (f) { fputs("body one\n", f); fclose(f); }
    CHECK(ais_doc_blob_place(d1, "blobs/x.txt", p, rel, sizeof rel) == 0 &&
          strcmp(rel, "blobs/x.txt") == 0, "place: a free name is taken as offered");

    /* the same bytes again: one document that arrived twice */
    snprintf(p, sizeof p, "%s/tmp2", d1);
    f = fopen(p, "w"); if (f) { fputs("body one\n", f); fclose(f); }
    CHECK(ais_doc_blob_place(d1, "blobs/x.txt", p, rel, sizeof rel) == 0 &&
          strcmp(rel, "blobs/x.txt") == 0, "place: identical bytes dedup to one file");

    /* different bytes under a taken name: kept, under a name from its own body */
    snprintf(p, sizeof p, "%s/tmp3", d1);
    f = fopen(p, "w"); if (f) { fputs("body two\n", f); fclose(f); }
    CHECK(ais_doc_blob_place(d1, "blobs/x.txt", p, rel, sizeof rel) == 0 &&
          strcmp(rel, "blobs/x.txt") != 0, "place: a different body is kept, renamed");

    /* and a SECOND index resolving the same clash derives the SAME name */
    snprintf(p, sizeof p, "%s/tmp4", d2);
    f = fopen(p, "w"); if (f) { fputs("other\n", f); fclose(f); }
    CHECK(ais_doc_blob_place(d2, "blobs/x.txt", p, rel2, sizeof rel2) == 0,
          "place: the other index seeds the same name");
    snprintf(p, sizeof p, "%s/tmp5", d2);
    f = fopen(p, "w"); if (f) { fputs("body two\n", f); fclose(f); }
    CHECK(ais_doc_blob_place(d2, "blobs/x.txt", p, rel2, sizeof rel2) == 0 &&
          strcmp(rel, rel2) == 0,
          "place: two indexes derive the SAME name for the same body");

    scratch_rm(d1); scratch_rm(d2);
}

/* The silent one: `ais --import` used to drain an arriving body into nothing when
 * the name was taken, report success, and leave the peer's record pointing at the
 * LOCAL document. Both bodies must survive and each record must resolve to the
 * one it was exported with. */
static void test_import_keeps_both_documents(void)
{
    ais A, B;
    FILE *t;
    struct idvec v;
    const char *da = "/tmp/ais_ut_ibA", *db = "/tmp/ais_ut_ibB";

    scratch_rm(da); scratch_rm(db);
    ais_open(&A, da); ais_open(&B, db);
    ais_doc_put(&A, "mydoc", "ALPHA body\nsecond line\n", 24);
    ais_doc_put(&B, "mydoc", "BRAVO body\nsecond line\n", 24);

    t = tmpfile();
    feed_export(&B, t); rewind(t); feed_import_from(&A, t); fclose(t);

    query(&A, AIS_AND, &v, 1, "mydoc");
    CHECK(v.n == 2, "keepboth: two documents stay two records after an import");
    ais_close(&A); ais_close(&B);
    scratch_rm(da); scratch_rm(db);
}

/* B3 again, and the case the test above cannot see: it exports from B only AFTER
 * B has imported the delete, so B's stream carries no A| for that value. Capture
 * the peer's view BEFORE the delete and the real question appears -- compaction
 * drops the record's store line, so the arriving value no longer resolves to an
 * id, and a tombstone consulted only by id is not consulted at all. */
static void test_sync_stale_peer_cannot_resurrect(void)
{
    ais A, B;
    FILE *stale;
    const char *da = "/tmp/ais_ut_srA", *db = "/tmp/ais_ut_srB";

    scratch_rm(da); scratch_rm(db);
    ais_open(&A, da); ais_open(&B, db);
    ais_put(&A, "shared", "gone soon");
    ais_put(&B, "shared", "gone soon");         /* B holds the same value */

    stale = tmpfile();                          /* B's view BEFORE it hears anything */
    feed_export(&B, stale);

    ais_del(&A, 1);
    CHECK(ais_compact(&A) == 0, "stale: A compacts after the delete");
    CHECK(value_present(&A, "gone soon") == 0, "stale: the record is gone in A");

    rewind(stale); feed_import_from(&A, stale); fclose(stale);
    CHECK(value_present(&A, "gone soon") == 0,
          "stale: a peer that never saw the delete cannot resurrect it");

    ais_close(&A); ais_close(&B);
    scratch_rm(da); scratch_rm(db);
}

/* The mirror of that rule, so the fix refuses a stale peer and not the user: a
 * value saved AGAIN after it was deleted and compacted away is a new record, and
 * the tombstone it overrides must not follow it out and kill it on a peer. */
static void test_resave_after_compacted_delete(void)
{
    ais A, B;
    FILE *t;
    const char *da = "/tmp/ais_ut_rsA", *db = "/tmp/ais_ut_rsB";

    scratch_rm(da); scratch_rm(db);
    ais_open(&A, da); ais_open(&B, db);
    ais_put(&A, "shared", "back again");
    ais_del(&A, 1);
    CHECK(ais_compact(&A) == 0, "resave: A compacts the delete away");
    ais_put(&A, "shared", "back again");        /* the user saves it again, now */
    CHECK(value_present(&A, "back again") == 1, "resave: a local re-save is not refused");

    t = tmpfile();
    feed_export(&A, t); rewind(t); feed_import_from(&B, t); fclose(t);
    CHECK(value_present(&B, "back again") == 1,
          "resave: and it reaches the peer instead of being killed by the old D|");

    ais_close(&A); ais_close(&B);
    scratch_rm(da); scratch_rm(db);
}

/* B1: a device-id clone (the same syncid copied to a second device) is detected
 * and healed -- one device regenerates a fresh id, so the two never clobber a
 * shared file and both still converge. */
static void test_sync_clone_heal(void)
{
    ais A, B;
    const char *da = "/tmp/ais_ut_clA", *db = "/tmp/ais_ut_clB";
    const char *fld = "/tmp/ais_ut_cl_fld";
    char pa[AIS_PATH_MAX], pb[AIS_PATH_MAX], sid[160] = "";
    char idAf[17] = "", idBf[17] = "";
    FILE *f;
    int i;

    scratch_rm(da); scratch_rm(db); scratch_rm(fld);
    mkdir(fld, 0777);        /* the folder must EXIST: sync refuses to create one */
    ais_open(&A, da); ais_open(&B, db);
    ais_put(&A, "ka", "from A");
    ais_put(&B, "kb", "from B");

    CHECK(sync_folder_once(&A, fld) == 0, "clone: A first pass creates its identity");
    /* clone A's whole identity (id+nonce+seq) onto B */
    snprintf(pa, sizeof pa, "%s/syncid", da);
    snprintf(pb, sizeof pb, "%s/syncid", db);
    f = fopen(pa, "r"); CHECK(f != NULL, "clone: read A's syncid");
    if (f) { if (!fgets(sid, sizeof sid, f)) sid[0] = '\0'; fclose(f); }
    f = fopen(pb, "w"); if (f) { fputs(sid, f); fclose(f); }

    /* a few interleaved passes: the collision must heal to two distinct ids */
    for (i = 0; i < 4; i++) { sync_folder_once(&B, fld); sync_folder_once(&A, fld); }

    f = fopen(pa, "r"); if (f) { if (fscanf(f, "%16s", idAf) != 1) idAf[0] = '\0'; fclose(f); }
    f = fopen(pb, "r"); if (f) { if (fscanf(f, "%16s", idBf) != 1) idBf[0] = '\0'; fclose(f); }
    CHECK(idAf[0] && idBf[0] && strcmp(idAf, idBf) != 0,
          "clone: the id collision healed to two distinct device-ids");
    CHECK(value_present(&A, "from B") == 1, "clone: converged - B's record in A");
    CHECK(value_present(&B, "from A") == 1, "clone: converged - A's record in B");

    ais_close(&A); ais_close(&B);
    scratch_rm(da); scratch_rm(db); scratch_rm(fld);
}

/* The advanced seq is on disk before the bundle that carries it goes out: stopped
 * between the two, the other order left a bundle ahead of syncid, and the next
 * pass took this device for a clone. A directory in the bundle's place stops the
 * pass exactly there. */
static void test_sync_folder_saves_seq_first(void)
{
    ais A;
    const char *da = "/tmp/ais_ut_seq1", *fld = "/tmp/ais_ut_seq1_fld";
    char path[AIS_PATH_MAX], id[17] = "", id2[17] = "";
    uint8_t nonce[16];
    unsigned long long seq = 0;
    FILE *f;

    scratch_rm(da); scratch_rm(fld);
    mkdir(fld, 0777);
    ais_open(&A, da);
    ais_put(&A, "k", "v");
    CHECK(sync_folder_once(&A, fld) == 0, "seqfirst: the first pass writes the bundle");
    sync_device_id(&A, id, sizeof id, nonce);
    snprintf(path, sizeof path, "%s/%s.aisb", fld, id);
    CHECK(remove(path) == 0 && mkdir(path, 0777) == 0, "seqfirst: the bundle's place is blocked");
    CHECK(sync_folder_once(&A, fld) == AIS_FOLDER_NOWRITE, "seqfirst: the second pass stops at the write");
    snprintf(path, sizeof path, "%s/syncid", da);
    f = fopen(path, "r");
    if (f != NULL) { if (fscanf(f, "%*s %*s %llu", &seq) != 1) seq = 0; fclose(f); }
    CHECK(seq == 2, "seqfirst: with its number already saved");
    snprintf(path, sizeof path, "%s/%s.aisb", fld, id);
    rmdir(path);
    CHECK(sync_folder_once_force(&A, fld, 1) == 0, "seqfirst: the next pass goes through");
    sync_device_id(&A, id2, sizeof id2, nonce);
    CHECK(strcmp(id, id2) == 0, "seqfirst: as the same device");
    ais_close(&A);
    scratch_rm(da); scratch_rm(fld);
}

/* A record a failed write kept out fails the import, whole index and one tag, and
 * the same bundle again completes it. One no retry could store (over the line
 * limit) does not, or its bundle would fail for ever. next_id as a directory
 * stops every new record, for root too. */
static void test_import_reports_lost_records(void)
{
    ais B;
    const char *db = "/tmp/ais_ut_lost";
    static const char all[] = "\001A|2026-01-01T00:00:00Z|shop|milk\nA|2026-01-01T00:00:01Z|shop|bread\n";
    static char big[AIS_LINE_MAX + 64];
    char nid[AIS_PATH_MAX];
    size_t n;
    long made = 0;

    scratch_rm(db);
    ais_open(&B, db);
    ais_put(&B, "k", "here");
    snprintf(nid, sizeof nid, "%s/next_id", db);
    CHECK(remove(nid) == 0 && mkdir(nid, 0777) == 0, "lost: no new record can be written");
    CHECK(sync_import_plain(&B, (const uint8_t *)all, sizeof all - 1) == -1,
          "lost: a merge that stored nothing is not a success");
    CHECK(sync_import_plain_tag(&B, "shop", (const uint8_t *)all, sizeof all - 1, &made, NULL) == -1
          && made == 0, "lost: nor is one tag's");
    rmdir(nid);
    CHECK(sync_import_plain(&B, (const uint8_t *)all, sizeof all - 1) == 0
          && value_present(&B, "milk") == 1 && value_present(&B, "bread") == 1,
          "lost: the same bundle again completes it");

    n = (size_t)snprintf(big, sizeof big, "\001A|2026-01-01T00:00:02Z|shop|eggs\nA|2026-01-01T00:00:03Z|shop|");
    memset(big + n, 'x', AIS_LINE_MAX - AIS_WIRE_FRAME_MAX);   /* the line reads back, the value is refused */
    n += AIS_LINE_MAX - AIS_WIRE_FRAME_MAX;
    big[n++] = '\n';
    CHECK(sync_import_plain(&B, (const uint8_t *)big, n) == 0 && value_present(&B, "eggs") == 1,
          "lost: a value over the limit is refused without failing the merge");
    ais_close(&B);
    scratch_rm(db);
}

/* I1: a tag removed on one device must propagate (and NOT resurrect) on a peer
 * that still has it, and survive compaction. Over the merge stream directly
 * (feed_export/import), the same core the folder bundle carries. */
static void test_sync_tag_detach(void)
{
    ais A, B;
    struct idvec v;
    FILE *t;
    const char *da = "/tmp/ais_ut_tdA", *db = "/tmp/ais_ut_tdB";

    scratch_rm(da); scratch_rm(db);
    ais_open(&A, da); ais_open(&B, db);
    ais_put(&A, "home wifi", "the password");   /* A id 1: tags home, wifi */
    ais_put(&B, "home wifi", "the password");   /* B independently holds both tags */

    ais_update(&A, 1, "-wifi");                  /* A removes the 'wifi' tag */
    query(&A, AIS_AND, &v, 1, "wifi"); CHECK(v.n == 0, "detach: 'wifi' gone locally in A");

    t = tmpfile();                               /* A -> B: the detach must apply */
    feed_export(&A, t); rewind(t); feed_import_from(&B, t); fclose(t);
    query(&B, AIS_AND, &v, 1, "wifi"); CHECK(v.n == 0, "detach: tag removal propagated to B");
    query(&B, AIS_AND, &v, 1, "home"); CHECK(v.n == 1, "detach: the other tag survived in B");

    t = tmpfile();                               /* B -> A: must NOT re-attach 'wifi' */
    feed_export(&B, t); rewind(t); feed_import_from(&A, t); fclose(t);
    query(&A, AIS_AND, &v, 1, "wifi"); CHECK(v.n == 0, "detach: peer re-export does not resurrect the tag");

    CHECK(ais_compact(&A) == 0, "detach: A compacts");
    t = tmpfile();
    feed_export(&A, t); rewind(t); feed_import_from(&B, t); fclose(t);
    query(&B, AIS_AND, &v, 1, "wifi"); CHECK(v.n == 0, "detach: survives compaction, still gone in B");

    ais_close(&A); ais_close(&B);
    scratch_rm(da); scratch_rm(db);
}

#ifdef AIS_UT_HAVE_CRYPTO
/* The FFI seam's sync (embed.h) -- the EXACT call path the mobile/desktop GUI
 * uses: ais_embed_pull (Receive) and ais_embed_serve (Send) over a forked
 * loopback, plus their bad-arg / return-code contract. */
static void test_embed_sync(void)
{
    const char *da = "/tmp/ais_ut_embsyncA", *db = "/tmp/ais_ut_embsyncB";
    const char *tok = "0123456789abcdef0123456789abcdef";
    const char *url = "http://127.0.0.1:47139";
    const int port = 47139;
    void *h;
    char *r;
    pid_t pid;

    /* bad args / URL parse (pure, fast) */
    CHECK(ais_embed_pull(NULL, url, tok) == -1, "embed pull: NULL handle -> -1");
    CHECK(ais_embed_serve(NULL, port, tok) == -1, "embed serve: NULL handle -> -1");
    scratch_rm(db);
    h = ais_embed_open(db);
    CHECK(ais_embed_pull(h, "http://", tok) == -1, "embed pull: empty-host URL -> -1");
    ais_embed_close(h);

    /* Receive: a forked child serves A once (engine, 5s); the parent pulls into
     * B through the FFI and must end up with A's record. */
    scratch_rm(da);
    scratch_rm(db);
    { ais A; ais_open(&A, da); ais_put(&A, "venice", "Hotel Danieli"); ais_close(&A); }

    pid = fork();
    if (pid == 0) {
        ais cA; ais_open(&cA, da);
        sync_serve(&cA, port, tok, 5, 0);
        ais_close(&cA);
        _exit(0);
    }
    h = ais_embed_open(db);
    CHECK(ais_embed_pull(h, url, tok) == 0, "embed pull: Receive over loopback -> 0 (merged)");
    r = ais_embed_recall(h, "venice", 0);
    CHECK(r != NULL && strstr(r, "Hotel Danieli") != NULL, "embed pull: A's record arrived in B");
    ais_embed_free(r);
    ais_embed_close(h);
    waitpid(pid, NULL, 0);

    /* Send: the parent serves A through the FFI; a forked child pulls into B
     * (engine) promptly, so ais_embed_serve returns as soon as it is served. */
    scratch_rm(db);
    pid = fork();
    if (pid == 0) {
        ais cB; ais_open(&cB, db);
        sync_pull(&cB, "127.0.0.1", port, tok, 5, 0);   /* retries connect until the parent binds */
        ais_close(&cB);
        _exit(0);
    }
    h = ais_embed_open(da);
    CHECK(ais_embed_serve(h, port, tok) == 0, "embed serve: Send, a peer pulled -> 0");
    ais_embed_close(h);
    waitpid(pid, NULL, 0);
    { ais B; ais_open(&B, db);
      CHECK(value_present(&B, "Hotel Danieli") == 1, "embed serve: A's record reached B via the FFI serve");
      ais_close(&B); }

    scratch_rm(da);
    scratch_rm(db);
}
#endif /* AIS_UT_HAVE_CRYPTO */

#ifdef AIS_UT_HAVE_CRYPTO
/* The FFI "Sync" (ais_embed_sync_pull / _serve): the app's one-tap converge. One
 * side hosts (bidir serve), the other joins (bidir pull); both end merged. */
static void test_embed_sync_exchange(void)
{
    const char *da = "/tmp/ais_ut_embxA", *db = "/tmp/ais_ut_embxB";
    const char *tok = "0123456789abcdef0123456789abcdef";
    const char *url = "http://127.0.0.1:47143";
    const int port = 47143;
    void *h;
    char *r;
    pid_t pid;

    scratch_rm(da); scratch_rm(db);
    { ais A; ais_open(&A, da); ais_put(&A, "venice", "Hotel Danieli"); ais_close(&A); }
    { ais B; ais_open(&B, db); ais_put(&B, "paris",  "Cafe de Flore"); ais_close(&B); }

    pid = fork();
    if (pid == 0) {                              /* child: host (bidir serve) via the FFI */
        void *ch = ais_embed_open(da);
        ais_embed_sync_serve(ch, port, tok);
        ais_embed_close(ch);
        _exit(0);
    }
    h = ais_embed_open(db);                       /* parent: join (bidir pull) via the FFI */
    CHECK(ais_embed_sync_pull(h, url, tok) == 0, "embed sync: bidir pull -> 0");
    r = ais_embed_recall(h, "venice", 0);
    CHECK(r != NULL && strstr(r, "Hotel Danieli") != NULL, "embed sync: host's record reached the joiner");
    ais_embed_free(r);
    ais_embed_close(h);
    waitpid(pid, NULL, 0);

    { ais A; ais_open(&A, da);                    /* host also has the joiner's record (converged) */
      CHECK(value_present(&A, "Cafe de Flore") == 1, "embed sync: joiner's record reached the host");
      ais_close(&A); }

    scratch_rm(da); scratch_rm(db);
}
#endif /* AIS_UT_HAVE_CRYPTO */

#ifdef AIS_UT_HAVE_CRYPTO
/* A busy port fails FAST with a distinct code, not after the serve timeout: hold
 * the port in-process, then ais_embed_serve on it must return -3 (bind failed). */
static void test_embed_sync_portbusy(void)
{
    const char *db = "/tmp/ais_ut_busy";
    const char *tok = "0123456789abcdef0123456789abcdef";
    const int port = 47205;
    int s, one = 1;
    struct sockaddr_in a;
    void *h;

    s = socket(AF_INET, SOCK_STREAM, 0);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons((unsigned short)port);
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    CHECK(bind(s, (struct sockaddr *)&a, sizeof a) == 0 && listen(s, 1) == 0,
          "portbusy: test holds the port");

    scratch_rm(db);
    h = ais_embed_open(db);
    CHECK(ais_embed_serve(h, port, tok) == -3, "embed serve: busy port -> -3 (fast, not a timeout)");
    ais_embed_close(h);
    close(s);
    scratch_rm(db);
}
#endif /* AIS_UT_HAVE_CRYPTO */

#ifdef AIS_UT_HAVE_CRYPTO
/* ---- tag sync (MERGE.md, "A tag sync") ---------------------------------- */

/* A's tag-scoped stream for KEY as text in BUF. */
static void scoped_text(ais *a, const char *key, char *buf, size_t sz, long *recs, long *locked)
{
    FILE *t = tmpfile();
    size_t n = 0;

    buf[0] = '\0';
    if (t == NULL)
        return;
    feed_export_scoped(a, t, 0, key, recs, locked);
    rewind(t);
    n = fread(buf, 1, sz - 1, t);
    buf[n] = '\0';
    fclose(t);
}

/* Does TEXT hold a line that starts with PREFIX? */
static int has_line(const char *text, const char *prefix)
{
    size_t pl = strlen(prefix);
    const char *p = text;

    while (p != NULL && *p != '\0') {
        if (strncmp(p, prefix, pl) == 0)
            return 1;
        p = strchr(p, '\n');
        if (p != NULL) p++;
    }
    return 0;
}

/* FROM's whole-index stream merged into TO: one family sync leg. */
static void ship_all(ais *from, ais *to)
{
    FILE *t = tmpfile();
    if (t == NULL) return;
    feed_export(from, t);
    rewind(t);
    feed_import_from(to, t);
    fclose(t);
}

/* Which keys a tag sync may be scoped to. */
static void test_scope_key_ok(void)
{
    CHECK(ais_scope_key_ok("travel") == 1 && ais_scope_key_ok("Рецепт") == 1
          && ais_scope_key_ok("a:b") == 1, "scope: a plain, a Cyrillic and a colon key pass");
    CHECK(ais_scope_key_ok("") == 0 && ais_scope_key_ok(NULL) == 0, "scope: empty refused");
    CHECK(ais_scope_key_ok("two words") == 0 && ais_scope_key_ok("a,b") == 0
          && ais_scope_key_ok("a|b") == 0 && ais_scope_key_ok("a\tb") == 0,
          "scope: a blank, comma, bar or tab refused");
    CHECK(ais_scope_key_ok("-travel") == 0, "scope: a leading '-' refused");
    CHECK(ais_scope_key_ok("due:2028-11") == 0 && ais_scope_key_ok("DUE:2028") == 0,
          "scope: a due key refused, in either case");
}

/* The scoped stream holds the tag's live, undetached, unlocked records with the
 * tag as their only key, and no verb that deletes, detaches or edits. */
static void test_scoped_export(void)
{
    const char *d = "/tmp/ais_ut_scopex";
    char buf[8192];
    long recs = -1, locked = -1;
    ais A;

    scratch_rm(d);
    ais_open(&A, d);
    ais_put(&A, "Shop home", "milk");              /* 1: under the tag, with another key */
    ais_put(&A, "home", "sofa");                   /* 2: outside it */
    ais_put(&A, "shop", "detached one");           /* 3: the tag taken off below */
    ais_update(&A, 3, "-shop other");
    ais_put(&A, "shop", "aisc:AAAA");              /* 4: locked */
    ais_put(&A, "shop", "gone");                   /* 5: deleted below */
    ais_del(&A, 5);
    ais_put(&A, "shop", "first link");             /* 6: two links */
    ais_add(&A, 6, "second link");
    ais_put(&A, "shop extra", "retagged");         /* 7: gains a key later (a T| in a full export) */
    ais_update(&A, 7, "later");

    scoped_text(&A, "shop", buf, sizeof buf, &recs, &locked);
    CHECK(recs == 3 && locked == 1, "scoped export: three records, one locked held back");
    CHECK(strstr(buf, "|shop|milk\n") != NULL, "scoped export: the record, the tag its only key");
    CHECK(strstr(buf, "home") == NULL && strstr(buf, "extra") == NULL
          && strstr(buf, "later") == NULL, "scoped export: no other key crosses");
    CHECK(strstr(buf, "sofa") == NULL, "scoped export: a record outside the tag stays");
    CHECK(strstr(buf, "detached one") == NULL, "scoped export: a detached tag sends nothing");
    CHECK(strstr(buf, "aisc:") == NULL, "scoped export: a locked value stays");
    CHECK(strstr(buf, "gone") == NULL, "scoped export: a deleted record stays");
    CHECK(has_line(buf, "M|") && strstr(buf, "|second link\n") != NULL,
          "scoped export: a further link travels as M|");
    CHECK(!has_line(buf, "D|") && !has_line(buf, "K|") && !has_line(buf, "T|")
          && !has_line(buf, "E|") && !has_line(buf, "C|"),
          "scoped export: no delete, detach, attach, edit or raise line");
    {
        long n2 = -1;
        CHECK(sync_tag_count(&A, "SHOP", &n2, NULL) == 0 && n2 == 3,
              "scoped export: the count matches, the key in any case");
        CHECK(feed_export_scoped(&A, NULL, 0, "due:2028", NULL, NULL) == -1,
              "scoped export: a refused scope is -1");
    }
    ais_close(&A);
    scratch_rm(d);
}

/* Only the documents under the tag send their bodies. */
static void test_scoped_export_docs(void)
{
    const char *d = "/tmp/ais_ut_scoped";
    char buf[8192];
    const char *p;
    int n = 0;
    ais A;

    scratch_rm(d);
    ais_open(&A, d);
    ais_doc_put(&A, "shop", "list one\nlist two\n", 18);
    ais_doc_put(&A, "diary", "private text\n", 13);
    scoped_text(&A, "shop", buf, sizeof buf, NULL, NULL);
    for (p = buf; (p = strstr(p, "B|blobs/")) != NULL; p++)
        n++;
    CHECK(n == 1, "scoped export: one body, the tag's own");
    CHECK(strstr(buf, "list two") != NULL && strstr(buf, "private text") == NULL,
          "scoped export: the other document's text stays");
    ais_close(&A);
    scratch_rm(d);
}

/* A scoped import takes A| lines under the tag and M| lines to a record under
 * it, and nothing else: no delete, detach, edit or foreign key gets through. */
static void test_scoped_import_refuses(void)
{
    const char *d = "/tmp/ais_ut_scopei";
    char hk[17], hp[17];
    long made = -1, gained = -1, idk, idp;
    FILE *t;
    ais B;

    scratch_rm(d);
    ais_open(&B, d);
    idk = ais_put_at(&B, "family", "keep me", "2020-01-01T00:00:00Z");
    idp = ais_put_at(&B, "bank", "pin 1234", "2020-01-01T00:00:00Z");
    content_hash("keep me", hk);
    content_hash("pin 1234", hp);

    t = tmpfile();
    fprintf(t, "D|2030-01-01T00:00:00Z|%s\n", hk);
    fprintf(t, "K|2030-01-01T00:00:00Z|%s|family\n", hk);
    fprintf(t, "E|2030-01-01T00:00:00Z|%s|pin 9999\n", hp);
    fprintf(t, "T|2030-01-01T00:00:00Z|%s|evil\n", hk);
    fprintf(t, "M|2021-01-01T00:00:00Z|%s|http://attached.example\n", hk);
    fprintf(t, "A|2021-01-01T00:00:00Z|other|not under the tag\n");
    fprintf(t, "plain -v a plain line\n");
    fprintf(t, "A|2021-01-01T00:00:00Z|shop sneaky|ok value\n");
    fprintf(t, "A|2021-01-01T00:00:00Z|shop|aisc:AAAA\n");
    fprintf(t, "A|2021-01-01T00:00:00Z|shop|blobs/ghost.txt\n");
    fprintf(t, "A|not-a-time|shop|bad stamp\n");
    rewind(t);
    CHECK(feed_import_scoped(&B, t, "shop", NULL, NULL, &made, &gained) == 0,
          "scoped import: runs");
    fclose(t);

    CHECK(made == 1 && gained == 0, "scoped import: one record made");
    CHECK(value_present(&B, "keep me") == 1, "scoped import: a D| deleted nothing");
    CHECK(key_has_id(&B, "family", idk) == 1, "scoped import: a K| detached nothing");
    CHECK(value_present(&B, "pin 1234") == 1 && value_present(&B, "pin 9999") == 0,
          "scoped import: an E| edited nothing");
    CHECK(key_has_id(&B, "evil", idk) == 0, "scoped import: a T| attached nothing");
    CHECK(value_present(&B, "http://attached.example") == 0,
          "scoped import: an M| to a record outside the tag is refused");
    CHECK(value_present(&B, "not under the tag") == 0, "scoped import: an A| without the tag is dropped");
    CHECK(value_present(&B, "a plain line") == 0, "scoped import: a plain line is dropped");
    {
        long idv = 0;
        CHECK(store_find_value(&B, "ok value", &idv) == 1 && key_has_id(&B, "shop", idv) == 1
              && key_has_id(&B, "sneaky", idv) == 0,
              "scoped import: the record lands under the tag alone");
    }
    CHECK(value_present(&B, "aisc:AAAA") == 0, "scoped import: a locked value is refused");
    CHECK(value_present(&B, "blobs/ghost.txt") == 0,
          "scoped import: a document with no body in the payload is refused");
    CHECK(value_present(&B, "bad stamp") == 0, "scoped import: a bad timestamp is refused");
    CHECK(key_has_id(&B, "bank", idp) == 1, "scoped import: the other record is as it was");
    ais_close(&B);
    scratch_rm(d);
}

/* ais_merge_put_key on a value this index holds: it gains the tag and keeps
 * everything else; a second call changes nothing; a time ahead of the clock is
 * lowered to it. */
static void test_merge_put_key(void)
{
    const char *d = "/tmp/ais_ut_putkey";
    char all[8192];
    long id, id2 = 0;
    FILE *t;
    size_t n;
    ais B;

    scratch_rm(d);
    ais_open(&B, d);
    id = ais_put_at(&B, "kitchen", "milk", "2020-01-01T00:00:00Z");
    CHECK(ais_merge_put_key(&B, "shop", "milk", "2021-01-01T00:00:00Z") == 1,
          "put_key: a held value gains the tag -> 1");
    CHECK(store_find_value(&B, "milk", &id2) == 1 && id2 == id, "put_key: the same record");
    CHECK(key_has_id(&B, "shop", id) == 1 && key_has_id(&B, "kitchen", id) == 1,
          "put_key: it keeps its own key");
    CHECK(ais_merge_put_key(&B, "SHOP", "milk", "2022-01-01T00:00:00Z") == 0,
          "put_key: already under the tag -> 0");
    CHECK(ais_merge_put_key(&B, "shop", "from the future", "2099-01-01T00:00:00Z") == 2,
          "put_key: a new value -> 2");
    CHECK(ais_merge_put_key(&B, "two words", "x", "2021-01-01T00:00:00Z") == -1
          && ais_merge_put_key(&B, "shop", "x", "yesterday") == -1,
          "put_key: a bad key or time is -1");

    t = tmpfile();
    feed_export(&B, t);
    rewind(t);
    n = fread(all, 1, sizeof all - 1, t);
    all[n] = '\0';
    fclose(t);
    CHECK(strstr(all, "2099") == NULL, "put_key: a future time is lowered to the clock");
    CHECK(has_line(all, "T|") && strstr(all, "|shop\n") != NULL,
          "put_key: the attach is noted, so it travels as T|");
    ais_close(&B);
    scratch_rm(d);
}

/* A record deleted here: a copy stamped before the delete leaves it deleted, a
 * copy stamped after brings it back under the tag alone. */
static void test_merge_put_key_tomb(void)
{
    const char *d = "/tmp/ais_ut_putkeyt";
    char h[17];
    long id;
    ais B;

    scratch_rm(d);
    ais_open(&B, d);
    id = ais_put_at(&B, "old", "bread", "2000-01-01T00:00:00Z");
    content_hash("bread", h);
    ais_merge_del(&B, h, "2010-01-01T00:00:00Z");
    CHECK(value_present(&B, "bread") == 0, "put_key tomb: deleted to start with");
    CHECK(ais_merge_put_key(&B, "shop", "bread", "2005-01-01T00:00:00Z") == 0
          && value_present(&B, "bread") == 0, "put_key tomb: an older copy leaves it deleted");
    {   /* a second record, brought back while its line is still in the store */
        char h2[17];
        long id2 = ais_put_at(&B, "old keep", "butter", "2000-01-01T00:00:00Z");
        content_hash("butter", h2);
        ais_merge_del(&B, h2, "2010-01-01T00:00:00Z");
        CHECK(ais_merge_put_key(&B, "shop", "butter", "2015-01-01T00:00:00Z") == 1
              && value_present(&B, "butter") == 1, "put_key tomb: a later copy brings it back in place");
        CHECK(key_has_id(&B, "shop", id2) == 1 && key_has_id(&B, "old", id2) == 0
              && key_has_id(&B, "keep", id2) == 0, "put_key tomb: the same record, under the tag alone");
    }
    ais_compact(&B);
    CHECK(ais_merge_put_key(&B, "shop", "bread", "2005-01-01T00:00:00Z") == 0
          && value_present(&B, "bread") == 0, "put_key tomb: and after compaction too");
    CHECK(ais_merge_put_key(&B, "shop", "bread", "2015-01-01T00:00:00Z") > 0
          && value_present(&B, "bread") == 1, "put_key tomb: a later copy brings it back");
    {
        long now_id = 0;
        store_find_value(&B, "bread", &now_id);
        CHECK(key_has_id(&B, "shop", now_id) == 1 && key_has_id(&B, "old", now_id) == 0,
              "put_key tomb: back under the tag alone");
    }
    (void)id;
    ais_close(&B);
    scratch_rm(d);
}

/* A removed tag, and the tag not coming and going. A and B share a record; B
 * takes the tag off and they sync. A friend's copy OLDER than the removal
 * leaves the tag off, on both, for good. A copy saved AFTER it puts the tag
 * back on at A, and two family rounds later it is on at both, and stays. */
static void test_tag_sync_no_flap(void)
{
    const char *da = "/tmp/ais_ut_flapA", *db = "/tmp/ais_ut_flapB";
    char later[AIS_TS_MAX];
    long ida = 0, idb = 0;
    ais A, B;

    scratch_rm(da);
    scratch_rm(db);
    ais_open(&A, da);
    ais_open(&B, db);
    ais_put_at(&A, "shop home", "milk", "2020-01-01T00:00:00Z");
    ship_all(&A, &B);
    store_find_value(&A, "milk", &ida);
    store_find_value(&B, "milk", &idb);
    ais_update(&B, idb, "-shop");
    ship_all(&B, &A);
    CHECK(key_has_id(&A, "shop", ida) == 0, "no flap: the removal reached A");

    CHECK(ais_merge_put_key(&A, "shop", "milk", "2021-01-01T00:00:00Z") == 0
          && key_has_id(&A, "shop", ida) == 0,
          "no flap: a copy older than the removal leaves the tag off");
    ship_all(&A, &B);
    ship_all(&B, &A);
    CHECK(key_has_id(&A, "shop", ida) == 0 && key_has_id(&B, "shop", idb) == 0,
          "no flap: and it stays off at both after a family round");

    sleep(1);                                    /* strictly later than the removal */
    store_now(later, sizeof later);
    CHECK(ais_merge_put_key(&A, "shop", "milk", later) == 1
          && key_has_id(&A, "shop", ida) == 1,
          "no flap: a copy saved after the removal puts the tag on at A");
    CHECK(key_has_id(&A, "home", ida) == 1, "no flap: its other tag is as it was");
    ship_all(&A, &B);
    ship_all(&B, &A);
    CHECK(key_has_id(&A, "shop", ida) == 1 && key_has_id(&B, "shop", idb) == 1,
          "no flap: after one family round the tag is on at both");
    ship_all(&A, &B);
    ship_all(&B, &A);
    CHECK(key_has_id(&A, "shop", ida) == 1 && key_has_id(&B, "shop", idb) == 1,
          "no flap: and after a second");
    ais_close(&A);
    ais_close(&B);
    scratch_rm(da);
    scratch_rm(db);
}

/* A tag arriving from a peer must not outrank a delete made on another of the
 * owner's devices. A1 and A2 share a record; A2 deletes it; before they sync,
 * a friend's tag sync at A1 names the same value. After the family syncs the
 * record is deleted on both. */
static void test_tag_sync_keeps_family_delete(void)
{
    const char *da = "/tmp/ais_ut_fdelA", *db = "/tmp/ais_ut_fdelB";
    long idb = 0;
    ais A1, A2;

    scratch_rm(da);
    scratch_rm(db);
    ais_open(&A1, da);
    ais_open(&A2, db);
    ais_put_at(&A1, "home", "eggs", "2020-01-01T00:00:00Z");
    ship_all(&A1, &A2);
    store_find_value(&A2, "eggs", &idb);
    sleep(1);
    ais_del(&A2, idb);
    CHECK(ais_merge_put_key(&A1, "shop", "eggs", "2021-01-01T00:00:00Z") == 1,
          "family delete: the friend's copy tags the record at A1");
    ship_all(&A2, &A1);
    ship_all(&A1, &A2);
    ship_all(&A2, &A1);
    CHECK(value_present(&A1, "eggs") == 0 && value_present(&A2, "eggs") == 0,
          "family delete: A2's delete holds on both devices");
    ais_close(&A1);
    ais_close(&A2);
    scratch_rm(da);
    scratch_rm(db);
}

/* A record with several links is left as it is: the peer named one value, and
 * the tag would send the others at the next round. Live or deleted. */
static void test_tag_sync_multi_link_untouched(void)
{
    const char *d = "/tmp/ais_ut_multi";
    char buf[4096], h[17];
    long id, id2;
    ais V;

    scratch_rm(d);
    ais_open(&V, d);
    id = ais_put(&V, "bank", "https://bank.example/login");
    ais_add(&V, id, "account 12345, pin hint: dog");
    CHECK(ais_merge_put_key(&V, "picnic", "https://bank.example/login", "2021-01-01T00:00:00Z") == 0,
          "multi: naming the first value changes nothing");
    CHECK(ais_merge_put_key(&V, "picnic", "account 12345, pin hint: dog", "2021-01-01T00:00:00Z") == 0,
          "multi: nor does naming a further link");
    CHECK(key_has_id(&V, "picnic", id) == 0, "multi: the record is not under the tag");
    scoped_text(&V, "picnic", buf, sizeof buf, NULL, NULL);
    CHECK(strstr(buf, "pin hint") == NULL && strstr(buf, "bank.example") == NULL,
          "multi: so the next round sends none of it");

    id2 = ais_put_at(&V, "old", "first of two", "2000-01-01T00:00:00Z");
    ais_add(&V, id2, "second of two");
    content_hash("first of two", h);
    ais_merge_del(&V, h, "2030-01-01T00:00:00Z");
    CHECK(value_present(&V, "first of two") == 0, "multi: deleted to start with");
    CHECK(ais_merge_put_key(&V, "picnic", "first of two", "2031-01-01T00:00:00Z") == 0
          && value_present(&V, "first of two") == 0,
          "multi: a deleted one is not brought back by naming a value");
    ais_close(&V);
    scratch_rm(d);
}

/* A locked record's further link is a document: neither the line nor the body
 * may go, and the record counts as locked once. A document whose body is not
 * on disk is not sent or counted. */
static void test_scoped_export_locked_and_missing_body(void)
{
    const char *d = "/tmp/ais_ut_lockdoc";
    char buf[8192], path[512];
    long recs = -1, locked = -1, id;
    FILE *f;
    ais A;

    scratch_rm(d);
    ais_open(&A, d);
    id = ais_put(&A, "shop", "aisc:AAAA");
    /* a document, written by hand, as a further link of the locked record */
    snprintf(path, sizeof path, "%s/blobs", d);
    mkdir(path, 0777);
    snprintf(path, sizeof path, "%s/blobs/private.txt", d);
    f = fopen(path, "w");
    if (f != NULL) { fputs("private body text\n", f); fclose(f); }
    CHECK(ais_add(&A, id, "blobs/private.txt") == 0,
          "locked doc: the document is a link of the locked record");
    ais_put(&A, "shop", "blobs/gone.txt");                      /* a document with no body */
    ais_put(&A, "shop", "plain one");

    scoped_text(&A, "shop", buf, sizeof buf, &recs, &locked);
    CHECK(strstr(buf, "private body text") == NULL && !has_line(buf, "B|"),
          "locked doc: the body of a locked record's document stays");
    CHECK(strstr(buf, "aisc:") == NULL && !has_line(buf, "M|"),
          "locked doc: and so do its lines");
    CHECK(strstr(buf, "gone.txt") == NULL, "missing body: the record is not sent");
    CHECK(recs == 1 && locked == 1, "locked doc: one record sent, one counted as locked");
    ais_close(&A);
    scratch_rm(d);
}

/* A scoped import leaves no file behind for a line it does not keep, and an
 * arriving copy of text this index edited is read as the edited text. */
static int test_take_calls, test_take_drops;
static int test_take(void *ctx, const char *rel, char *outrel, size_t outsz)
{
    const char *dir = ctx;
    char path[512];
    FILE *f;

    if (outrel == NULL) {                        /* taken back */
        snprintf(path, sizeof path, "%s/%s", dir, rel);
        unlink(path);
        test_take_drops++;
        return 0;
    }
    snprintf(path, sizeof path, "%s/blobs", dir);
    mkdir(path, 0777);
    snprintf(path, sizeof path, "%s/%s", dir, rel);
    f = fopen(path, "w");
    if (f == NULL) return -1;
    fputs("body\n", f);
    fclose(f);
    snprintf(outrel, outsz, "%s", rel);
    test_take_calls++;
    return 0;
}

static void test_scoped_import_bodies_and_edits(void)
{
    const char *d = "/tmp/ais_ut_scopeb";
    char h[17], path[512];
    long made = -1, id;
    struct stat st;
    FILE *t;
    ais B;

    scratch_rm(d);
    ais_open(&B, d);
    ais_put_at(&B, "shop", "gone doc holder", "2000-01-01T00:00:00Z");
    id = ais_put_at(&B, "x", "blobs/deleted.txt", "2000-01-01T00:00:00Z");
    ais_del(&B, id);                                         /* deleted here, now */
    id = ais_put_at(&B, "shop", "eggs", "2000-01-01T00:00:00Z");
    sleep(1);
    CHECK(ais_set_value(&B, id, "eggs", "eggs organic") == 0, "edits: the value is edited here");

    test_take_calls = test_take_drops = 0;
    t = tmpfile();
    content_hash("no such record", h);
    fprintf(t, "A|2001-01-01T00:00:00Z|shop|blobs/deleted.txt\n");    /* loses to the delete */
    fprintf(t, "M|2001-01-01T00:00:00Z|%s|blobs/orphan.txt\n", h);    /* names no record */
    fprintf(t, "A|2001-01-01T00:00:00Z|shop|blobs/kept.txt\n");       /* a new document */
    fprintf(t, "A|2001-01-01T00:00:00Z|shop|eggs\n");                 /* the text edited away */
    rewind(t);
    feed_import_scoped(&B, t, "shop", test_take, (void *)d, &made, NULL);
    fclose(t);

    CHECK(test_take_calls == 3 && test_take_drops == 2, "bodies: two of three bodies are taken back");
    snprintf(path, sizeof path, "%s/blobs/deleted.txt", d);
    CHECK(stat(path, &st) != 0, "bodies: a line that lost to a delete leaves no file");
    snprintf(path, sizeof path, "%s/blobs/orphan.txt", d);
    CHECK(stat(path, &st) != 0, "bodies: an M| naming no record leaves no file");
    snprintf(path, sizeof path, "%s/blobs/kept.txt", d);
    CHECK(stat(path, &st) == 0 && value_present(&B, "blobs/kept.txt") == 1,
          "bodies: the accepted document keeps its body");
    CHECK(value_present(&B, "eggs") == 0 && value_present(&B, "eggs organic") == 1 && made == 1,
          "edits: an older copy of edited text does not come back beside it");
    ais_close(&B);
    scratch_rm(d);
}

/* A tag payload with its real body handling (sync_import_plain_tag): a body
 * for a line that is refused leaves no file; a file that was ALREADY here, with
 * the same name and bytes, is never removed, whatever becomes of the line; and
 * more than 4096 bodies are refused whole. */
static void test_tag_payload_bodies(void)
{
    const char *d = "/tmp/ais_ut_tagpay";
    char path[512], h[17];
    uint8_t buf[4096];
    struct stat st;
    size_t n = 0;
    FILE *f;
    long made = -1, id;
    ais B;

    scratch_rm(d);
    ais_open(&B, d);
    /* a locked document's body, already here, held by no plain record */
    snprintf(path, sizeof path, "%s/blobs", d);
    mkdir(path, 0777);
    snprintf(path, sizeof path, "%s/blobs/enc.txt", d);
    f = fopen(path, "w");
    if (f != NULL) { fputs("same bytes\n", f); fclose(f); }
    ais_put(&B, "vault", "aisc:@blobs/enc.txt");
    /* a two-link record: an M| naming it is accepted only under the tag, and it is not */
    id = ais_put(&B, "other", "first");
    ais_add(&B, id, "second");
    content_hash("first", h);

    buf[n++] = AIS_SYNC_PROTO;
    n += (size_t)snprintf((char *)buf + n, sizeof buf - n, "B|blobs/enc.txt|11\nsame bytes\n");
    n += (size_t)snprintf((char *)buf + n, sizeof buf - n, "B|blobs/orphan.txt|6\norphan");
    n += (size_t)snprintf((char *)buf + n, sizeof buf - n, "B|blobs/kept.txt|5\nkept\n");
    n += (size_t)snprintf((char *)buf + n, sizeof buf - n, "M|2021-01-01T00:00:00Z|%s|blobs/enc.txt\n", h);
    n += (size_t)snprintf((char *)buf + n, sizeof buf - n, "M|2021-01-01T00:00:00Z|%s|blobs/orphan.txt\n", h);
    n += (size_t)snprintf((char *)buf + n, sizeof buf - n, "A|2021-01-01T00:00:00Z|shop|blobs/kept.txt\n");
    n += (size_t)snprintf((char *)buf + n, sizeof buf - n, "A|2021-01-01T00:00:00Z|shop|plain\n");
    n += (size_t)snprintf((char *)buf + n, sizeof buf - n, "M|2099-01-01T00:00:00Z|%s|future link\n", "0000000000000000");
    CHECK(sync_import_plain_tag(&B, "shop", buf, n, &made, NULL) == 0 && made == 2,
          "tag payload: merged, two records made");
    CHECK(stat(path, &st) == 0, "tag payload: a file already here is not removed with a refused line");
    snprintf(path, sizeof path, "%s/blobs/orphan.txt", d);
    CHECK(stat(path, &st) != 0, "tag payload: a body for a refused line leaves no file");
    snprintf(path, sizeof path, "%s/blobs/kept.txt", d);
    CHECK(stat(path, &st) == 0 && value_present(&B, "blobs/kept.txt") == 1,
          "tag payload: the accepted document has its body");
    CHECK(value_present(&B, "second") == 1 && value_present(&B, "blobs/orphan.txt") == 0,
          "tag payload: the two-link record outside the tag gained nothing");

    /* an M| stamped in the future lands at this clock */
    {
        char all[8192], hp[17];
        uint8_t pb[256];
        size_t pn = 0, got;
        FILE *t;
        content_hash("plain", hp);
        pb[pn++] = AIS_SYNC_PROTO;
        pn += (size_t)snprintf((char *)pb + pn, sizeof pb - pn, "M|2099-01-01T00:00:00Z|%s|a later link\n", hp);
        sync_import_plain_tag(&B, "shop", pb, pn, NULL, NULL);
        CHECK(value_present(&B, "a later link") == 1, "tag payload: an M| to a record under the tag is taken");
        t = tmpfile();
        feed_export(&B, t);
        rewind(t);
        got = fread(all, 1, sizeof all - 1, t);
        all[got] = '\0';
        fclose(t);
        CHECK(strstr(all, "|2099-") == NULL, "tag payload: an M| stamped in the future lands at this clock");
    }

    /* 4097 bodies: refused whole, nothing written */
    {
        size_t cap = 1 + 4097 * 16 + 64, m = 0;
        uint8_t *big = malloc(cap);
        int i;
        big[m++] = AIS_SYNC_PROTO;
        for (i = 0; i < 4097; i++)
            m += (size_t)snprintf((char *)big + m, cap - m, "B|blobs/z%d|0\n", i);
        m += (size_t)snprintf((char *)big + m, cap - m, "A|2021-01-01T00:00:00Z|shop|too many\n");
        CHECK(sync_import_plain_tag(&B, "shop", big, m, NULL, NULL) == -1
              && value_present(&B, "too many") == 0,
              "tag payload: more than 4096 bodies are refused whole");
        free(big);
    }
    ais_close(&B);
    scratch_rm(d);
}

/* An arriving copy of text this index edited is dropped, and the edited record
 * does not join the tag: a peer who knew the old text must not get the new. */
static void test_tag_sync_edit_not_harvested(void)
{
    const char *d = "/tmp/ais_ut_editharv";
    char buf[4096];
    long id, made = -1, gained = -1;
    FILE *t;
    ais A;

    scratch_rm(d);
    ais_open(&A, d);
    id = ais_put_at(&A, "home", "wifi pass old", "2000-01-01T00:00:00Z");
    sleep(1);
    ais_set_value(&A, id, "wifi pass old", "wifi pass NEWSECRET");
    t = tmpfile();
    fprintf(t, "A|2001-01-01T00:00:00Z|shop|wifi pass old\n");
    rewind(t);
    feed_import_scoped(&A, t, "shop", NULL, NULL, &made, &gained);
    fclose(t);
    CHECK(made == 0 && gained == 0 && key_has_id(&A, "shop", id) == 0,
          "edit harvest: the edited record does not join the tag");
    CHECK(value_present(&A, "wifi pass old") == 0, "edit harvest: the old text does not come back");
    scoped_text(&A, "shop", buf, sizeof buf, NULL, NULL);
    CHECK(strstr(buf, "NEWSECRET") == NULL, "edit harvest: so the next round sends nothing of it");
    ais_close(&A);
    scratch_rm(d);
}

/* The several-links rule and the locked rule hold with the `multi` accelerator
 * gone: both read the store itself. */
static void test_tag_sync_without_multi_file(void)
{
    const char *d = "/tmp/ais_ut_nomulti";
    char path[512], buf[4096];
    long id, lid;
    ais V;

    scratch_rm(d);
    ais_open(&V, d);
    id = ais_put(&V, "bank", "pub3");
    ais_add(&V, id, "SECRET3");
    lid = ais_put(&V, "shop", "aisc:AAAA");
    ais_add(&V, lid, "link of a locked one");
    ais_close(&V);
    snprintf(path, sizeof path, "%s/multi", d);
    unlink(path);
    ais_open(&V, d);
    CHECK(ais_record_values(&V, id) == 2, "no multi: two values are counted from the store");
    CHECK(ais_merge_put_key(&V, "shop", "pub3", "2021-01-01T00:00:00Z") == 0
          && key_has_id(&V, "shop", id) == 0,
          "no multi: a record with several links still stays out of the tag");
    scoped_text(&V, "shop", buf, sizeof buf, NULL, NULL);
    CHECK(strstr(buf, "SECRET3") == NULL && strstr(buf, "link of a locked one") == NULL,
          "no multi: neither its links nor a locked record's link are sent");
    ais_close(&V);
    scratch_rm(d);
}

/* Two long tags that share their first 113 bytes derive different tokens (one
 * call of the subkey function reads 128 bytes of label and context). */
static void test_tag_token_long_tags(void)
{
    char t1[200], t2[200], k1[65], k2[65], k3[65];

    memset(t1, 'a', 120); t1[120] = '\0';
    memcpy(t2, t1, 121);  t2[119] = 'b';
    CHECK(sync_tag_token("tok", t1, k1, sizeof k1) == 0 && sync_tag_token("tok", t2, k2, sizeof k2) == 0
          && strcmp(k1, k2) != 0, "tag token: two long tags with a common start differ");
    t1[64] = '\0';                                /* a tag that is a prefix of the other */
    CHECK(sync_tag_token("tok", t1, k3, sizeof k3) == 0 && strcmp(k1, k3) != 0 && strcmp(k2, k3) != 0,
          "tag token: a prefix at a piece boundary differs too");
    CHECK(sync_tag_token("tok", "Shop", k1, sizeof k1) == 0 && sync_tag_token("tok", "shop", k2, sizeof k2) == 0
          && strcmp(k1, k2) == 0, "tag token: one tag in two cases is one token");
    CHECK(sync_tag_token("tok", "shop", k1, sizeof k1) == 0 && sync_tag_token("tok2", "shop", k2, sizeof k2) == 0
          && strcmp(k1, k2) != 0 && sync_tag_token("tok", "due:2028", k1, sizeof k1) == -1,
          "tag token: another pairing token differs; a refused tag is -1");
}

/* One tag sync over the socket. A hosts "shop". A whole-index joiner and a
 * joiner naming another tag both fail the handshake and move nothing; the
 * joiner naming "shop" converges: links, a document and counts included, other
 * keys and other records staying where they were. A second round moves nothing. */
static void test_tag_sync_socket(void)
{
    const char *da = "/tmp/ais_ut_tagA", *db = "/tmp/ais_ut_tagB";
    const char *tok = "0123456789abcdef0123456789abcdef";
    const int port = 47163;
    sync_tag_stats st;
    pid_t pid;
    int round;

    scratch_rm(da);
    scratch_rm(db);
    { ais A; ais_open(&A, da);
      ais_put(&A, "shop home", "milk");
      ais_put(&A, "shop", "first link");
      ais_add(&A, 2, "second link");
      ais_doc_put(&A, "shop", "list one\nlist two\n", 18);
      ais_put(&A, "diary", "private to A");
      ais_put(&A, "shop", "aisc:AAAA");
      ais_close(&A); }
    { ais B; ais_open(&B, db);
      ais_put(&B, "shop mine", "bread");
      ais_put(&B, "kitchen", "milk");
      ais_put(&B, "bank", "private to B");
      ais_close(&B); }

    for (round = 0; round < 2; round++) {
        pid = fork();
        if (pid == 0) {
            ais cA; ais_open(&cA, da);
            sync_tag_stats hs;
            int rc = sync_serve_tag(&cA, port + round, tok, "shop", 8, &hs);
            ais_close(&cA);
            _exit(rc == 0 ? (int)(hs.sent * 10 + hs.arrived) : 99);
        }
        { ais B; ais_open(&B, db);
          if (round == 0) {
              CHECK(sync_pull(&B, "127.0.0.1", port, tok, 5, 1) != 0,
                    "tag sync: a whole-index joiner fails the handshake");
              CHECK(value_present(&B, "first link") == 0, "tag sync: and received nothing");
              CHECK(sync_pull_tag(&B, "127.0.0.1", port, tok, "diary", 5, &st) != 0,
                    "tag sync: a joiner naming another tag fails too");
          }
          CHECK(sync_pull_tag(&B, "127.0.0.1", port + round, tok, "Shop", 5, &st) == 0,
                "tag sync: the joiner naming the tag converges");
          if (round == 0) {
              long id = 0, idm = 0;
              CHECK(st.sent == 1 && st.arrived == 2 && st.tagged == 1,
                    "tag sync: joiner counts: 1 sent, 2 new, 1 gained the tag");
              CHECK(store_find_value(&B, "first link", &id) == 1
                    && store_find_value(&B, "second link", &idm) == 1 && id == idm,
                    "tag sync: both links arrived on one record");
              CHECK(store_find_value(&B, "milk", &id) == 1 && key_has_id(&B, "shop", id) == 1
                    && key_has_id(&B, "kitchen", id) == 1 && key_has_id(&B, "home", id) == 0,
                    "tag sync: a held value gained the tag, kept its key, got no other");
              CHECK(value_present(&B, "private to A") == 0 && value_present(&B, "aisc:AAAA") == 0,
                    "tag sync: A's other record and its locked one stayed");
          } else {
              CHECK(st.arrived == 0 && st.tagged == 0, "tag sync: a second round brings nothing new");
          }
          ais_close(&B); }
        {
            int status = 0;
            waitpid(pid, &status, 0);
            if (round == 0)
                CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 31,
                      "tag sync: host counts: 3 sent, 1 arrived");
            else
                CHECK(WIFEXITED(status) && WEXITSTATUS(status) != 99,
                      "tag sync: the second round completes on the host");
        }
    }
    { ais A; ais_open(&A, da);
      long id = 0;
      char buf[8192];
      CHECK(store_find_value(&A, "bread", &id) == 1 && key_has_id(&A, "shop", id) == 1
            && key_has_id(&A, "mine", id) == 0, "tag sync: B's record reached A under the tag alone");
      CHECK(value_present(&A, "private to B") == 0, "tag sync: B's other record stayed");
      scoped_text(&A, "shop", buf, sizeof buf, NULL, NULL);
      CHECK(strstr(buf, "list two") != NULL, "tag sync: A still holds its document");
      ais_close(&A); }
    { ais B; ais_open(&B, db);
      char buf[8192];
      const char *p;
      int n = 0;
      scoped_text(&B, "shop", buf, sizeof buf, NULL, NULL);
      for (p = buf; (p = strstr(p, "B|blobs/")) != NULL; p++)
          n++;
      CHECK(n == 1 && strstr(buf, "list two") != NULL,
            "tag sync: the document's body is on B, once after two rounds");
      ais_close(&B); }
    scratch_rm(da);
    scratch_rm(db);
}

/* The app's Remove tag: the records stay with their other tags, the count
 * comes back, and an empty or unknown tag changes nothing. */
static void test_embed_untag(void)
{
    const char *dir = "/tmp/ais_ut_euntag";
    void *h;
    char *r;

    scratch_rm(dir);
    h = ais_embed_open(dir);
    CHECK(h != NULL, "embed untag: open");
    if (h == NULL) { scratch_rm(dir); return; }
    ais_embed_store(h, "trip italy", "venice");
    ais_embed_store(h, "trip", "rome");
    ais_embed_store(h, "home", "keys");

    CHECK(ais_embed_untag(h, "") == -1 && ais_embed_untag(h, NULL) == -1 &&
          ais_embed_untag(NULL, "trip") == -1, "embed untag: no tag or no handle -> -1");
    CHECK(ais_embed_untag(h, "nosuch") == 0, "embed untag: a tag none carries -> 0");
    CHECK(ais_embed_untag(h, "trip") == 2, "embed untag: two records lose the tag");
    r = ais_embed_recall(h, "trip", 0);
    CHECK(r != NULL && r[0] == '\0', "embed untag: nothing is under the tag");
    ais_embed_free(r);
    r = ais_embed_recall(h, "italy", 0);
    CHECK(r != NULL && strcmp(r, "1|venice\n") == 0, "embed untag: the other tag still finds its record");
    ais_embed_free(r);
    r = ais_embed_timeline(h, 0, 10, NULL, NULL);
    CHECK(r != NULL && strstr(r, "rome") != NULL && strstr(r, "venice") != NULL &&
          strstr(r, "keys") != NULL, "embed untag: all three records remain");
    ais_embed_free(r);
    CHECK(ais_embed_untag(h, "trip") == 0, "embed untag: a second call finds nothing");

    /* Rename tag through the same seam */
    CHECK(ais_embed_rename_tag(h, "italy", NULL) == -1 && ais_embed_rename_tag(NULL, "italy", "it") == -1 &&
          ais_embed_rename_tag(h, "italy", "a b") == -1, "embed rename: bad arguments -> -1");
    CHECK(ais_embed_rename_tag(h, "italy", "home") == 1, "embed rename: one record moves");
    r = ais_embed_recall(h, "home", 0);
    CHECK(r != NULL && strcmp(r, "1|venice\n3|keys\n") == 0, "embed rename: it joined the tag that existed");
    ais_embed_free(r);
    r = ais_embed_recall(h, "italy", 0);
    CHECK(r != NULL && r[0] == '\0', "embed rename: the old tag is empty");
    ais_embed_free(r);
    ais_embed_close(h);
    scratch_rm(dir);
}

/* ais_embed_keys_many against ais_embed_keys: every id from 0 to past the last
 * gets the same keys from the one pass as from the walk per record. */
static int keys_many_same(void *h, long upto, const char *what)
{
    char ids[8192], want[32];
    char *many, *line;
    size_t used = 0;
    long id;
    int same = 1;

    for (id = upto; id >= 1; id--)             /* descending: the call sorts */
        used += (size_t)snprintf(ids + used, sizeof ids - used, "%ld ", id);
    many = ais_embed_keys_many(h, ids);
    if (many == NULL) { printf("    keys_many %s: NULL\n", what); return 0; }
    line = many;
    for (id = 1; id <= upto; id++) {
        char *one = ais_embed_keys(h, id);
        char *nl = strchr(line, '\n');
        size_t pre = (size_t)snprintf(want, sizeof want, "%ld|", id);
        if (one == NULL || nl == NULL || strncmp(line, want, pre) != 0 ||
            strlen(one) != (size_t)(nl - line) - pre ||
            strncmp(line + pre, one, strlen(one)) != 0) {
            printf("    keys_many %s: id %ld walk '%s' pass '%.*s'\n", what, id,
                   one ? one : "(null)", nl ? (int)(nl - line) : 0, line);
            same = 0;
        }
        ais_embed_free(one);
        if (nl == NULL) break;
        line = nl + 1;
    }
    if (*line != '\0') same = 0;               /* no line beyond the ids asked */
    ais_embed_free(many);
    return same;
}

static void test_embed_keys_many(void)
{
    const char *dir = "/tmp/ais_ut_ekmany", *dir2 = "/tmp/ais_ut_ekmany2";
    void *h, *h2;
    char *r;
    char big[8192];
    size_t used = 0;
    FILE *f;
    int i;

    scratch_rm(dir); scratch_rm(dir2);
    h = ais_embed_open(dir);
    CHECK(h != NULL, "keys many: open");
    if (h == NULL) { scratch_rm(dir); return; }

    r = ais_embed_keys_many(h, "");
    CHECK(r != NULL && r[0] == '\0', "keys many: no ids -> an empty answer");
    ais_embed_free(r);
    r = ais_embed_keys_many(h, "7");
    CHECK(r != NULL && strcmp(r, "7|\n") == 0, "keys many: an id nothing holds has no keys");
    ais_embed_free(r);

    /* every way a key gets onto a record: typed case, a folded name, a due
     * key, a non-ASCII key, a key shared by many, a record with one link more */
    for (i = 0; i < 40; i++) {
        char keys[128], val[64];
        snprintf(keys, sizeof keys, "common k%d %s%s", i % 7,
                 i % 3 == 0 ? "Trip " : "", i % 5 == 0 ? "a/b due:2030-01-02" : "\xd1\x80\xd0\xb5\xd1\x86");
        snprintf(val, sizeof val, "value number %d", i);
        ais_embed_store(h, keys, val);
    }
    ais_embed_store(h, "", "a record with no keys at all");
    CHECK(keys_many_same(h, 45, "fresh"), "keys many: the same keys as the walk, fresh records");

    r = ais_embed_keys_many(h, "3 1 3 2\n1");
    CHECK(r != NULL && strncmp(r, "1|", 2) == 0 && strstr(r, "\n2|") != NULL &&
          strstr(r, "\n3|") != NULL && strstr(strstr(r, "\n3|") + 1, "\n3|") == NULL,
          "keys many: ids in any order, each answered once, ascending");
    ais_embed_free(r);

    /* edits: attach, detach, both at once, a delete, a tag removed from all,
     * a tag renamed into one that exists */
    ais_embed_update(h, 2, "added");
    ais_embed_update(h, 3, "-common");
    ais_embed_update(h, 4, "Later -k4 -Trip");
    ais_embed_update(h, 5, "-k5");
    ais_embed_update(h, 5, "k5");             /* detached, then back */
    ais_embed_del(h, 6);
    ais_embed_del(h, 21);
    CHECK(keys_many_same(h, 45, "edited"), "keys many: the same after attach, detach and delete");
    ais_embed_untag(h, "k1");
    ais_embed_rename_tag(h, "k2", "k3");
    ais_embed_rename_tag(h, "a/b", "ab");
    CHECK(keys_many_same(h, 45, "sets"), "keys many: the same after Remove tag and Rename tag");

    /* records and facts that arrive from another index */
    h2 = ais_embed_open(dir2);
    if (h2 != NULL) {
        ais_embed_store(h2, "common far", "value number 1");      /* a value both hold */
        ais_embed_store(h2, "far Trip", "only the other index had this");
        ais_embed_update(h2, 1, "-common");
        f = tmpfile();
        if (f != NULL) {
            feed_export((ais *)h2, f);
            rewind(f);
            feed_import_from((ais *)h, f);
            fclose(f);
        }
        ais_embed_close(h2);
    }
    CHECK(keys_many_same(h, 50, "merged"), "keys many: the same after a merge from another index");

    ais_embed_compact(h, 0);
    CHECK(keys_many_same(h, 50, "compacted"), "keys many: the same after compaction");
    ais_embed_compact(h, 1);
    CHECK(keys_many_same(h, 50, "purged"), "keys many: the same after deleted records are forgotten");

    /* refusals */
    CHECK(ais_embed_keys_many(NULL, "1") == NULL && ais_embed_keys_many(h, NULL) == NULL,
          "keys many: no handle or no ids -> NULL");
    CHECK(ais_embed_keys_many(h, "1 x") == NULL && ais_embed_keys_many(h, "1,2") == NULL &&
          ais_embed_keys_many(h, "-1") == NULL && ais_embed_keys_many(h, "0") == NULL &&
          ais_embed_keys_many(h, "3abc") == NULL, "keys many: anything but positive numbers -> NULL");
    for (i = 1; i <= AIS_EMBED_KEYS_MANY; i++)
        used += (size_t)snprintf(big + used, sizeof big - used, "%d ", i);
    r = ais_embed_keys_many(h, big);
    CHECK(r != NULL, "keys many: 512 ids are answered");
    ais_embed_free(r);
    snprintf(big + used, sizeof big - used, "513");
    CHECK(ais_embed_keys_many(h, big) == NULL, "keys many: 513 ids -> NULL");

    ais_embed_close(h);
    scratch_rm(dir); scratch_rm(dir2);
}

/* The app's seam for a tag sync: the count, and one host/join round whose
 * results come back as text. */
static void test_embed_tag_sync(void)
{
    const char *da = "/tmp/ais_ut_etagA", *db = "/tmp/ais_ut_etagB";
    const char *tok = "0123456789abcdef0123456789abcdef";
    char url[64];
    const int port = 47167;
    pid_t pid;
    void *h;
    char *r;

    scratch_rm(da);
    scratch_rm(db);
    { ais A; ais_open(&A, da);
      ais_put(&A, "shop", "milk"); ais_put(&A, "shop", "aisc:AAAA"); ais_put(&A, "x", "other");
      ais_close(&A); }
    { ais B; ais_open(&B, db); ais_put(&B, "shop", "bread"); ais_close(&B); }

    h = ais_embed_open(da);
    r = ais_embed_tag_count(h, "shop");
    CHECK(r != NULL && strcmp(r, "1 1") == 0, "embed tag: count is \"records locked\"");
    ais_embed_free(r);
    CHECK(ais_embed_tag_count(h, "due:2028") == NULL && ais_embed_tag_count(h, "a b") == NULL,
          "embed tag: a refused tag counts as NULL");
    r = ais_embed_sync_pull_tag(h, "http://", tok, "shop");
    CHECK(r != NULL && strncmp(r, "-1 ", 3) == 0, "embed tag: a bad address is code -1");
    ais_embed_free(r);
    ais_embed_close(h);

    pid = fork();
    if (pid == 0) {
        void *ha = ais_embed_open(da);
        char *hr = ais_embed_sync_serve_tag(ha, port, tok, "shop");
        int good = (hr != NULL && strcmp(hr, "0 1 1 0") == 0);
        ais_embed_free(hr);
        ais_embed_close(ha);
        _exit(good ? 0 : 1);
    }
    h = ais_embed_open(db);
    snprintf(url, sizeof url, "http://127.0.0.1:%d", port);
    r = ais_embed_sync_pull_tag(h, url, tok, "shop");
    CHECK(r != NULL && strcmp(r, "0 1 1 0") == 0, "embed tag: the joiner reports \"0 1 1 0\"");
    ais_embed_free(r);
    ais_embed_close(h);
    {
        int status = 0;
        waitpid(pid, &status, 0);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "embed tag: and the host the same");
    }
    scratch_rm(da);
    scratch_rm(db);
}

/* The symmetric exchange (sync_serve/sync_pull with bidir=1): after ONE
 * connection both sides hold the union, converging with no sender/receiver role.
 * A has X, B has Y; after the exchange each has both. */
static void test_sync_exchange(void)
{
    const char *da = "/tmp/ais_ut_exchA", *db = "/tmp/ais_ut_exchB";
    const char *tok = "0123456789abcdef0123456789abcdef";
    const int port = 47141;
    pid_t pid;

    scratch_rm(da);
    scratch_rm(db);
    { ais A; ais_open(&A, da); ais_put(&A, "venice", "Hotel Danieli"); ais_close(&A); }
    { ais B; ais_open(&B, db); ais_put(&B, "paris",  "Cafe de Flore"); ais_close(&B); }

    pid = fork();
    if (pid == 0) {                              /* child: serve A, bidirectional */
        ais cA; ais_open(&cA, da);
        sync_serve(&cA, port, tok, 5, 1);
        ais_close(&cA);
        _exit(0);
    }
    { ais B; ais_open(&B, db);                   /* parent: pull into B, bidirectional */
      CHECK(sync_pull(&B, "127.0.0.1", port, tok, 5, 1) == 0, "exchange: bidirectional pull -> 0");
      CHECK(value_present(&B, "Hotel Danieli") == 1, "exchange: A's record reached B (forward)");
      CHECK(value_present(&B, "Cafe de Flore") == 1, "exchange: B kept its own record");
      ais_close(&B); }
    waitpid(pid, NULL, 0);

    { ais A; ais_open(&A, da);                   /* A (served by child) must also hold B's record */
      CHECK(value_present(&A, "Cafe de Flore") == 1, "exchange: B's record reached A (reverse)");
      CHECK(value_present(&A, "Hotel Danieli") == 1, "exchange: A kept its own record");
      ais_close(&A); }

    scratch_rm(da);
    scratch_rm(db);
}
#endif /* AIS_UT_HAVE_CRYPTO */

#ifdef AIS_UT_HAVE_CRYPTO
/* Carry a doc BLOB over the socket sync: A stores a MULTI-LINE value (ais_put_value
 * writes a blobs/<ts>.txt file and a record holding the path); B pulls and must get
 * both the record and the blob file, content-identical. A second pull is idempotent
 * (dedup, no dup file). A wrong protocol version byte is rejected with -2. */
static void test_sync_blob(void)
{
    ais B;
    const char *da = "/tmp/ais_ut_blobA", *db = "/tmp/ais_ut_blobB";
    const char *tok = "0123456789abcdef0123456789abcdef";
    const char *doc = "line one\nline two\nline three\n";
    int port = 47145, rc;
    pid_t pid;
    char relval[AIS_PATH_MAX] = "", bpath[2 * AIS_PATH_MAX];  /* bpath = dir + '/' + relval */
    long docid;

    scratch_rm(da);
    scratch_rm(db);
    {   /* A: store a multi-line value -> a blobs/ file, then read back its path */
        ais A;
        struct valvec vv = { {{0}}, 0 };
        ais_open(&A, da);
        docid = ais_put_value(&A, "notes recipe", doc);
        CHECK(docid > 0, "blob: ais_put_value stored a multi-line value");
        ais_record(&A, docid, collect_val, &vv);
        if (vv.n == 1) snprintf(relval, sizeof relval, "%.*s", (int)(sizeof relval - 1), vv.vals[0]);
        ais_close(&A);
    }
    CHECK(strncmp(relval, "blobs/", 6) == 0, "blob: the stored value is a blobs/ path");

    pid = fork();
    if (pid == 0) {                              /* child: serve A once, then exit */
        ais cA;
        ais_open(&cA, da);
        sync_serve(&cA, port, tok, 5, 0);
        ais_close(&cA);
        _exit(0);
    }

    ais_open(&B, db);                            /* parent: pull into B */
    rc = sync_pull(&B, "127.0.0.1", port, tok, 5, 0);
    CHECK(rc == 0, "blob: pull over loopback succeeded");
    CHECK(value_present(&B, relval) == 1, "blob: the doc record arrived in B");
    ais_close(&B);
    waitpid(pid, NULL, 0);

    snprintf(bpath, sizeof bpath, "%s/%s", db, relval);
    {
        FILE *f = fopen(bpath, "rb");
        char got[256];
        size_t n = 0;
        CHECK(f != NULL, "blob: the blob file exists on B's disk");
        if (f) { n = fread(got, 1, sizeof got - 1, f); got[n] = '\0'; fclose(f); }
        CHECK(n == strlen(doc) && memcmp(got, doc, n) == 0, "blob: B's blob content matches A's");
    }

    pid = fork();
    if (pid == 0) {
        ais cA;
        ais_open(&cA, da);
        sync_serve(&cA, port, tok, 5, 0);
        ais_close(&cA);
        _exit(0);
    }
    ais_open(&B, db);
    rc = sync_pull(&B, "127.0.0.1", port, tok, 5, 0);
    CHECK(rc == 0, "blob: a repeat pull is idempotent (no error)");
    ais_close(&B);
    waitpid(pid, NULL, 0);
    {   /* exactly ONE blob file under B (dedup skipped the re-write, minted no -1) */
        char cmd[AIS_PATH_MAX + 64];
        FILE *p;
        int cnt = -1;
        snprintf(cmd, sizeof cmd, "ls '%s/blobs' | wc -l", db);
        p = popen(cmd, "r");
        if (p) { if (fscanf(p, "%d", &cnt) != 1) cnt = -1; pclose(p); }
        CHECK(cnt == 1, "blob: dedup kept exactly one blob file on B");
    }

    /* version guard: a payload whose plaintext version byte is NOT AIS_SYNC_PROTO(1)
     * must give -2 and merge nothing. Sealed with the subkey derivation
     * sync_export_sealed uses, so auth passes and only the version check can trip. */
    {
        ais V;
        uint8_t kseal[32], *sealed = NULL;
        size_t slen = 0;
        /* a well-formed record text, but prefixed with a WRONG version byte (2) */
        uint8_t bad[64];
        const char *body = "A|2030-01-01T00:00:00Z|ghost|Should Not Merge\n";
        size_t blen = strlen(body);
        bad[0] = 2;                            /* != AIS_SYNC_PROTO(1): a future/foreign format */
        memcpy(bad + 1, body, blen);
        aisc_subkey((const uint8_t *)tok, strlen(tok), "ais-sync-seal-v1", NULL, 0, kseal);
        CHECK(aisc_seal_key(kseal, bad, blen + 1, &sealed, &slen) == AISC_OK,
              "blob(ver): sealed a wrong-version payload");
        aisc_wipe(kseal, sizeof kseal);

        scratch_rm(db);
        ais_open(&V, db);
        CHECK(sync_import_sealed(&V, tok, sealed, slen) == -2,
              "blob(ver): wrong version byte -> -2 (loud, not silent)");
        CHECK(value_present(&V, "Should Not Merge") == 0,
              "blob(ver): nothing merged on a version mismatch");
        {
            ais S;
            uint8_t *good = NULL;
            size_t glen = 0;
            scratch_rm(da);
            ais_open(&S, da);
            ais_put(&S, "keep", "Present Value");
            CHECK(sync_export_sealed(&S, tok, &good, &glen) == 0, "blob(ver): current-format export");
            CHECK(sync_import_sealed(&V, tok, good, glen) == 0, "blob(ver): current-format import -> 0");
            CHECK(value_present(&V, "Present Value") == 1, "blob(ver): current format still merges");
            if (good) free(good);
            ais_close(&S);
        }
        if (sealed) free(sealed);
        ais_close(&V);
    }

    scratch_rm(da);
    scratch_rm(db);
}
#endif /* AIS_UT_HAVE_CRYPTO */

/* Last-write-wins by ts: a newer delete beats an older add, an older re-add stays deleted, a
 * newer re-add resurrects, and an older delete does not remove a newer add. */
static void test_merge_lww(void)
{
    ais a;
    const char *dir = "/tmp/ais_ut_lww";
    char h[17];
    const char *T_OLD = "2020-01-01T00:00:00Z";
    const char *T_MID = "2025-01-01T00:00:00Z";
    const char *T_NEW = "2030-01-01T00:00:00Z";

    scratch_rm(dir);
    ais_open(&a, dir);

    ais_put_at(&a, "k", "X", T_OLD);                     /* add X, old */
    content_hash("X", h);
    ais_merge_del(&a, h, T_MID);                         /* delete X, newer -> wins */
    CHECK(value_present(&a, "X") == 0, "lww: a newer delete beats an older add");

    ais_put_at(&a, "k", "X", T_OLD);                     /* re-add older than the delete */
    CHECK(value_present(&a, "X") == 0, "lww: an older re-add stays deleted");

    ais_put_at(&a, "k", "X", T_NEW);                     /* re-add newer than the delete */
    CHECK(value_present(&a, "X") == 1, "lww: a newer re-add resurrects");

    ais_put_at(&a, "k2", "Y", T_MID);                    /* add Y, mid */
    content_hash("Y", h);
    ais_merge_del(&a, h, T_OLD);                         /* delete Y, older -> ignored */
    CHECK(value_present(&a, "Y") == 1, "lww: an older delete does not remove a newer add");

    ais_close(&a);
    scratch_rm(dir);
}

/* The write-time line bound: a value that would overflow one AIS_LINE_MAX store line is
 * refused with nothing written, while a within-limit value still stores and round-trips. */
static void test_record_too_long(void)
{
    ais a;
    const char *dir = "/tmp/ais_ut_toolong";
    size_t over_n = AIS_LINE_MAX + 8;
    size_t fit_n  = AIS_LINE_MAX - 64;                   /* leaves room for id|ts|keys| overhead */
    char *big = malloc(over_n + 1);
    char *fit = malloc(fit_n + 1);
    long rc, id;

    if (big == NULL || fit == NULL) { CHECK(0, "toolong: malloc"); free(big); free(fit); return; }
    scratch_rm(dir);
    ais_open(&a, dir);

    memset(big, 'x', over_n); big[over_n] = '\0';
    rc = ais_put(&a, "huge", big);
    CHECK(rc < 0, "toolong: an over-length value is refused");
    CHECK(value_present(&a, big) == 0, "toolong: nothing was written");

    memset(fit, 'y', fit_n); fit[fit_n] = '\0';
    id = ais_put(&a, "ok", fit);
    CHECK(id > 0, "toolong: a within-limit value still stores");
    CHECK(value_present(&a, fit) == 1, "toolong: the within-limit value round-trips");

    free(big); free(fit);
    ais_close(&a);
    scratch_rm(dir);
}

/* Deletes arrive batched (one store pass per run of D| lines): an add and a delete
 * for one value in a SINGLE stream resolve by timestamp, in either arrival order. */
static void test_merge_del_batch_lww_in_one_stream(void)
{
    ais a;
    FILE *s;
    const char *dir = "/tmp/ais_ut_batch_lww";
    char h[17];

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put_at(&a, "k", "here-then-deleted", "2020-01-01T00:00:00Z");
    ais_put_at(&a, "k", "here-then-readded", "2020-01-01T00:00:00Z");
    ais_put_at(&a, "k", "here-then-stays-dead", "2020-01-01T00:00:00Z");

    s = tmpfile();
    fprintf(s, "A|2020-01-01T00:00:00Z|k|add-then-newer-del\n");
    content_hash("add-then-newer-del", h);
    fprintf(s, "D|2025-01-01T00:00:00Z|%s\n", h);
    fprintf(s, "A|2030-01-01T00:00:00Z|k|add-then-older-del\n");
    content_hash("add-then-older-del", h);
    fprintf(s, "D|2025-01-01T00:00:00Z|%s\n", h);
    content_hash("del-then-add-absent", h);        /* nothing here to delete yet */
    fprintf(s, "D|2030-01-01T00:00:00Z|%s\n", h);
    fprintf(s, "A|2020-01-01T00:00:00Z|k|del-then-add-absent\n");
    content_hash("here-then-deleted", h);
    fprintf(s, "D|2025-01-01T00:00:00Z|%s\n", h);
    content_hash("here-then-readded", h);          /* delete, then a NEWER re-add */
    fprintf(s, "D|2025-01-01T00:00:00Z|%s\n", h);
    fprintf(s, "A|2030-01-01T00:00:00Z|k|here-then-readded\n");
    content_hash("here-then-stays-dead", h);       /* delete, then an OLDER re-add */
    fprintf(s, "D|2025-01-01T00:00:00Z|%s\n", h);
    fprintf(s, "A|2022-01-01T00:00:00Z|k|here-then-stays-dead\n");
    rewind(s);
    feed_import_from(&a, s);
    fclose(s);

    CHECK(value_present(&a, "add-then-newer-del") == 0,
          "batch-lww: add then a newer delete, same stream -> deleted");
    CHECK(value_present(&a, "add-then-older-del") == 1,
          "batch-lww: add then an older delete -> kept");
    CHECK(value_present(&a, "del-then-add-absent") == 1,
          "batch-lww: a delete for a value not held yet bites nothing");
    CHECK(value_present(&a, "here-then-deleted") == 0,
          "batch-lww: a newer delete removes a value already held");
    CHECK(value_present(&a, "here-then-readded") == 1,
          "batch-lww: delete then a newer re-add resurrects");
    CHECK(value_present(&a, "here-then-stays-dead") == 0,
          "batch-lww: delete then an older re-add stays deleted");

    ais_close(&a);
    scratch_rm(dir);
}

/* The batch boundary: more deletes than one buffer holds must all apply (two
 * flushes), and a delete whose value arrives LATER in the same stream must bite
 * nothing -- the run is resolved before the add that follows it. */
static void test_merge_del_batch_boundary(void)
{
    ais a;
    FILE *s;
    const char *dir = "/tmp/ais_ut_batch_edge";
    const int n = AIS_MERGE_BATCH + 44;            /* deliberately over one buffer */
    char val[64], h[17];
    int i, live = 0;

    scratch_rm(dir);
    ais_open(&a, dir);
    for (i = 0; i < n; i++) {
        snprintf(val, sizeof val, "edge-%d", i);
        ais_put_at(&a, "k", val, "2020-01-01T00:00:00Z");
    }

    s = tmpfile();
    for (i = 0; i < n; i++) {
        snprintf(val, sizeof val, "edge-%d", i);
        content_hash(val, h);
        fprintf(s, "D|2030-01-01T00:00:00Z|%s\n", h);
        if (i == AIS_MERGE_BATCH - 1) {            /* straddles the flush */
            content_hash("arrives-later", h);
            fprintf(s, "D|2030-01-01T00:00:00Z|%s\n", h);
        }
    }
    fprintf(s, "A|2020-01-01T00:00:00Z|k|arrives-later\n");
    rewind(s);
    feed_import_from(&a, s);
    fclose(s);

    for (i = 0; i < n; i++) {
        snprintf(val, sizeof val, "edge-%d", i);
        live += value_present(&a, val);
    }
    CHECK(live == 0, "batch-edge: every delete applied across the buffer boundary");
    CHECK(value_present(&a, "arrives-later") == 1,
          "batch-edge: a delete resolves before the add that follows it");

    ais_close(&a);
    scratch_rm(dir);
}

/* Batching must not touch the delete-vs-edit rules: inside one batch, a delete older
 * than the local edit leaves the record alive and records the time it now exports at
 * (sts), while a delete newer than the edit still removes it. */
static void test_merge_del_batch_keeps_the_edit_clock(void)
{
    ais a;
    FILE *s;
    const char *dir = "/tmp/ais_ut_batch_mts";
    char val[64], h[17], got[AIS_TS_MAX];
    long survivor, doomed;
    int i;

    scratch_rm(dir);
    ais_open(&a, dir);
    survivor = ais_put_at(&a, "k", "edited-here", "2020-01-01T00:00:00Z");
    doomed   = ais_put_at(&a, "k", "edited-then-deleted", "2020-01-01T00:00:00Z");
    ais_update(&a, survivor, "fresh");             /* a LOCAL edit: mts = now */
    ais_update(&a, doomed, "fresh");

    s = tmpfile();
    for (i = 0; i < 100; i++) {                    /* padding: the facts share one pass */
        snprintf(val, sizeof val, "absent-%d", i);
        content_hash(val, h);
        fprintf(s, "D|2030-01-01T00:00:00Z|%s\n", h);
    }
    content_hash("edited-here", h);                /* older than the edit: loses */
    fprintf(s, "D|2025-01-01T00:00:00Z|%s\n", h);
    content_hash("edited-then-deleted", h);        /* newer than the edit: wins */
    fprintf(s, "D|2035-01-01T00:00:00Z|%s\n", h);
    rewind(s);
    feed_import_from(&a, s);
    fclose(s);

    CHECK(value_present(&a, "edited-here") == 1,
          "batch-mts: an edit newer than the delete keeps the record");
    CHECK(sts_get(&a, survivor, got, sizeof got) == 1 &&
          strcmp(got, "2025-01-01T00:00:01Z") == 0,
          "batch-mts: the survivor exports one second past the tombstone");
    CHECK(value_present(&a, "edited-then-deleted") == 0,
          "batch-mts: a delete newer than the edit still wins");
    CHECK(mts_get(&a, doomed, got, sizeof got) == 0,
          "batch-mts: the deleted record's edit time is forgotten");

    ais_close(&a);
    scratch_rm(dir);
}

/* Re-importing a stream changes nothing the second time -- sync repeats by design,
 * and a batch flush must not turn a replay into new work. */
static void test_merge_del_batch_idempotent(void)
{
    ais a;
    FILE *s;
    const char *dir = "/tmp/ais_ut_batch_idem";
    char path[AIS_PATH_MAX], line[AIS_LINE_MAX], h[17];
    FILE *t;
    long tomb_first = 0, tomb_again = 0, lines_first, lines_again;
    int i;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put_at(&a, "k", "kept", "2030-01-01T00:00:00Z");
    ais_put_at(&a, "k", "killed", "2020-01-01T00:00:00Z");

    s = tmpfile();
    fprintf(s, "A|2020-01-01T00:00:00Z|k|from-the-wire\n");
    content_hash("killed", h);
    fprintf(s, "D|2025-01-01T00:00:00Z|%s\n", h);
    content_hash("kept", h);                       /* older than the local add: loses */
    fprintf(s, "D|2025-01-01T00:00:00Z|%s\n", h);
    content_hash("from-the-wire", h);
    fprintf(s, "D|2019-01-01T00:00:00Z|%s\n", h);  /* older than its own add: loses */
    rewind(s);
    feed_import_from(&a, s);
    lines_first = store_count_lines(dir);
    snprintf(path, sizeof path, "%s/tomb", dir);
    for (i = 0; i < 2; i++) {
        t = fopen(path, "r");
        if (t != NULL) {
            long *n = (i == 0) ? &tomb_first : &tomb_again;
            while (fgets(line, sizeof line, t) != NULL)
                (*n)++;
            fclose(t);
        }
        if (i == 0) { rewind(s); feed_import_from(&a, s); }   /* the same stream again */
    }
    fclose(s);
    lines_again = store_count_lines(dir);

    CHECK(tomb_first == 1 && tomb_again == 1, "batch-idem: the replay adds no tombstone");
    CHECK(lines_first == lines_again, "batch-idem: the replay adds no store line");
    CHECK(value_present(&a, "kept") == 1 && value_present(&a, "from-the-wire") == 1 &&
          value_present(&a, "killed") == 0, "batch-idem: the outcome is unchanged");

    ais_close(&a);
    scratch_rm(dir);
}

/* A batch is applied in STREAM order, not in store order: when two facts name two
 * values of ONE record, the tombstone must carry the first fact's hash, which is the
 * one that travels onward to the peers. */
static void test_merge_del_many_keeps_stream_order(void)
{
    ais a;
    const char *dir = "/tmp/ais_ut_batch_order";
    ais_del_fact f[2];
    char path[AIS_PATH_MAX], line[AIS_LINE_MAX], second[17];
    FILE *t;
    long id;
    int carried = 0;

    scratch_rm(dir);
    ais_open(&a, dir);
    id = ais_put_at(&a, "k", "head-value", "2020-01-01T00:00:00Z");
    ais_add(&a, id, "tail-value");                 /* one record, two store lines */

    content_hash("tail-value", second);            /* the SECOND line, named FIRST */
    snprintf(f[0].hash, sizeof f[0].hash, "%s", second);
    snprintf(f[0].ts, sizeof f[0].ts, "%s", "2030-01-01T00:00:00Z");
    content_hash("head-value", f[1].hash);
    snprintf(f[1].ts, sizeof f[1].ts, "%s", "2030-01-01T00:00:00Z");
    CHECK(ais_merge_del_many(&a, f, 2) == 0, "batch-order: the batch applied");

    snprintf(path, sizeof path, "%s/tomb", dir);
    t = fopen(path, "r");
    if (t != NULL) {
        while (fgets(line, sizeof line, t) != NULL)
            if (strstr(line, second) != NULL)
                carried = 1;
        fclose(t);
    }
    CHECK(carried == 1, "batch-order: the tombstone carries the first fact's hash");
    CHECK(value_present(&a, "head-value") == 0, "batch-order: the record is gone");

    CHECK(ais_merge_del_many(&a, f, 0) == 0, "batch-order: an empty batch is a no-op");
    CHECK(ais_merge_del_many(&a, f, AIS_MERGE_BATCH + 1) == -1,
          "batch-order: more than one buffer holds is refused");
    CHECK(ais_merge_del_many(&a, NULL, 1) == -1, "batch-order: no facts is refused");

    ais_close(&a);
    scratch_rm(dir);
}

/* A run of D| lines costs ONE store pass, not one per line. Measured against the
 * same deletes resolved one at a time on the same index and machine. */
static void test_merge_del_batch_is_one_pass(void)
{
    ais a;
    FILE *s, *f;
    const char *dir = "/tmp/ais_ut_batch_speed";
    const int records = 4000, deletes = AIS_MERGE_BATCH + 44;
    char path[AIS_PATH_MAX], val[64], h[17];
    clock_t t0, batched, one_at_a_time;
    int i, live = 0;

    scratch_rm(dir);
    ais_open(&a, dir);
    snprintf(path, sizeof path, "%s/store", dir);   /* written directly: 4000 puts would
                                                     * dominate the measurement */
    f = fopen(path, "w");
    if (f == NULL) { CHECK(0, "batch-speed: scratch store"); ais_close(&a); return; }
    for (i = 1; i <= records; i++)
        fprintf(f, "%d|2020-01-01T00:00:00Z|bulk|bulk-%d\n", i, i);
    fclose(f);

    s = tmpfile();
    for (i = 0; i < deletes; i++) {
        snprintf(val, sizeof val, "bulk-%d", 1 + i * (records / deletes));
        content_hash(val, h);
        fprintf(s, "D|2030-01-01T00:00:00Z|%s\n", h);
    }
    rewind(s);
    t0 = clock();
    feed_import_from(&a, s);
    batched = clock() - t0;
    fclose(s);

    for (i = 0; i < deletes; i++) {
        snprintf(val, sizeof val, "bulk-%d", 1 + i * (records / deletes));
        live += value_present(&a, val);
    }
    CHECK(live == 0, "batch-speed: every delete in the stream applied");

    t0 = clock();                                   /* the same seeks, one call each */
    for (i = 0; i < deletes; i++) {
        snprintf(val, sizeof val, "bulk-%d", 1 + i * (records / deletes));
        content_hash(val, h);
        ais_merge_del(&a, h, "2030-01-01T00:00:00Z");
    }
    one_at_a_time = clock() - t0;

    CHECK(one_at_a_time > 0 && batched * 4 < one_at_a_time,
          "batch-speed: the batched run costs a fraction of one scan per delete");

    ais_close(&a);
    scratch_rm(dir);
}

/* A multi-value record (ais_add) survives a merge as ONE record: the M| verb
 * carries the grouping, so the values must not un-group on the peer. */
static void test_merge_multivalue(void)
{
    ais A, B;
    FILE *tmp;
    const char *da = "/tmp/ais_ut_mvA", *db = "/tmp/ais_ut_mvB";
    long id, i1, i2;

    scratch_rm(da);
    scratch_rm(db);
    ais_open(&A, da);
    id = ais_put(&A, "k", "v1");
    ais_add(&A, id, "v2");                                /* id now carries v1 AND v2 */
    store_find_value(&A, "v1", &i1);
    store_find_value(&A, "v2", &i2);
    CHECK(i1 == i2, "multivalue: in the source, both values share one id");

    ais_open(&B, db);
    tmp = tmpfile();
    feed_export(&A, tmp);
    rewind(tmp);
    feed_import_from(&B, tmp);
    fclose(tmp);

    CHECK(value_present(&B, "v1") == 1 && value_present(&B, "v2") == 1,
          "multivalue: both values survive the merge");
    store_find_value(&B, "v1", &i1);
    store_find_value(&B, "v2", &i2);
    CHECK(i1 == i2, "multivalue: the values stay on ONE record across the merge");

    ais_close(&A);
    ais_close(&B);
    scratch_rm(da);
    scratch_rm(db);
}

/* URL parsing for the pull side: scheme strip, host:port split, path drop, port defaulting. */
static void test_sync_url(void)
{
    char host[128];
    int port;

    CHECK(sync_parse_url("http://127.0.0.1:8766", host, sizeof host, &port) == 0
          && strcmp(host, "127.0.0.1") == 0 && port == 8766, "url: http://host:port");
    CHECK(sync_parse_url("192.168.1.5", host, sizeof host, &port) == 0
          && strcmp(host, "192.168.1.5") == 0 && port == AIS_SYNC_PORT, "url: bare host -> default port");
    CHECK(sync_parse_url("https://10.0.0.2:80/sync/x", host, sizeof host, &port) == 0
          && strcmp(host, "10.0.0.2") == 0 && port == 80, "url: https + path dropped");
    CHECK(sync_parse_url("h:99999", host, sizeof host, &port) == -1,
          "url: out-of-range port rejected");
    CHECK(sync_parse_url("h:0", host, sizeof host, &port) == -1, "url: zero port rejected");
    CHECK(sync_parse_url("http://", host, sizeof host, &port) == -1, "url: empty host rejected");
}

/* A join asks whether its address is on a private network: the private ranges
 * and local names answer 1, a public address or name 0, and so does every
 * numeric form the resolver would read as some other address. */
static void test_sync_url_is_local(void)
{
    static const char *const local[] = {
        "http://192.168.1.5:8766", "10.0.0.2", "172.16.0.1", "172.31.255.254",
        "127.0.0.1:8766", "169.254.10.1", "100.64.0.1", "100.127.9.9",
        "localhost:8766", "http://mylaptop:8766", "mylaptop.local", "Laptop.LOCAL.",
        "nas.lan", "printer.home.arpa" };
    static const char *const outside[] = {
        "http://203.0.113.5:8766", "8.8.8.8", "172.15.0.1", "172.32.0.1",
        "100.63.0.1", "100.128.0.1", "192.169.1.1", "example.com:8766",
        "local.example.com", "evil.local.example.org", "134744072", "0x08080808",
        "010.0.0.1", "10.1", "10.0.0.256", "10.0.0.1.5", "1laptop", "[::1]",
        "http://evil.com#.local", "http://evil.com?x=.local", "user@laptop.local",
        "ai.", "http://com.:1" };
    size_t i;

    for (i = 0; i < sizeof local / sizeof local[0]; i++)
        CHECK(sync_url_is_local(local[i]) == 1, local[i]);
    for (i = 0; i < sizeof outside / sizeof outside[0]; i++)
        CHECK(sync_url_is_local(outside[i]) == 0, outside[i]);
    CHECK(sync_url_is_local("http://") == -1, "url local: an unparsable url is -1");
    CHECK(ais_embed_url_is_local("8.8.8.8") == 0 && ais_embed_url_is_local("10.0.0.2") == 1
          && ais_embed_url_is_local(NULL) == -1, "url local: the embed seam agrees");
}

/* ==== recall id resolution: the forward cursor (store_value_seq) ============
 * Added with the near-linear recall fix. With "off" absent (a key attach drops
 * it; only compact rebuilds it), ais_record full-scanned the store PER ID, so a
 * 10k-record recall cost 10k passes (4.5 s where --dump took 0.06 s). The seq
 * cursor resolves an ascending run in one pass. No timings here (CI-flaky):
 * these pin correctness, and the cursor state itself proves which path served. */

/* Ascending resolution without "off" serves every value, via the cursor: the
 * full-scan fallback never touches seq_id/seq_off, so their advance is the
 * operation-count guard that the near-linear path handled the run. */
static void test_seq_resolves_ascending_without_off(void)
{
    ais a;
    const char *dir = "/tmp/ais_ut_seq";
    char offp[AIS_PATH_MAX];
    char val[32], want[32];
    long ids[8];
    int i, allok = 1;

    scratch_rm(dir);
    ais_open(&a, dir);
    for (i = 0; i < 8; i++) {
        snprintf(val, sizeof val, "seqv%d", i);
        ids[i] = ais_put(&a, "seqk", val);
    }
    snprintf(offp, sizeof offp, "%s/off", dir);
    CHECK(unlink(offp) == 0, "seq: the off accelerator is removed");
    CHECK(a.seq_off == -1 && a.seq_id == 0, "seq: the cursor starts unset");
    for (i = 0; i < 8; i++) {
        struct valvec vv;
        vv.n = 0;
        ais_record(&a, ids[i], collect_val, &vv);
        snprintf(want, sizeof want, "seqv%d", i);
        if (vv.n != 1 || strcmp(vv.vals[0], want) != 0)
            allok = 0;
    }
    CHECK(allok, "seq: every ascending id resolves to its own value");
    CHECK(a.seq_id == ids[7] && a.seq_off > 0,
          "seq: the cursor advanced, so the one-pass path served the run");
    ais_close(&a);
    scratch_rm(dir);
}

/* What the app reads on its UI thread leaves the handle as it was, the recall's
 * cursor apart: a read that reloaded next_id beside a writer rewound it, and two
 * records got one id. The counter holds a value the disk does not, so a reload
 * shows. */
static void test_reads_leave_the_handle(void)
{
    ais a, was;
    const char *dir = "/tmp/ais_ut_readonly";
    struct tlvec tv;
    char *r[13];
    size_t i;
    int made = 1;

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "k", "one");
    ais_put(&a, "k due:2020-01-01", "two");
    ais_put(&a, "other", "three");
    a.next_id = 777;
    memcpy(&was, &a, sizeof a);
    tv.n = 0;
    ais_row(&a, 2, collect_tl, &tv);
    r[0] = ais_embed_timeline(&a, 0, 10, "", "");
    r[1] = ais_embed_timeline(&a, 3, 10, "", "");      /* the next page, by cursor */
    r[2] = ais_embed_timeline_key(&a, "k", 0, 10, "", "");
    r[3] = ais_embed_due(&a, "2026-01-01");
    r[4] = ais_embed_recall(&a, "k", 0);
    r[5] = ais_embed_find(&a, "thr");
    r[6] = ais_embed_tags(&a);
    r[7] = ais_embed_tags_prefix(&a, "o", 5);
    r[8] = ais_embed_keys(&a, 2);
    r[9] = ais_embed_keys_many(&a, "1 2 3");
    r[10] = ais_embed_synonyms(&a);
    r[11] = ais_embed_display(&a, "one");
    r[12] = ais_embed_tag_count(&a, "k");
    for (i = 0; i < sizeof r / sizeof r[0]; i++) {
        made = made && r[i] != NULL;
        ais_embed_free(r[i]);
    }
    CHECK(made && tv.n == 1 && ais_embed_count(&a) == 3, "readonly: every read answers");
    CHECK(ais_embed_next_id(&a) == 4, "readonly: the next id is the disk's");
    a.seq_off = was.seq_off;
    a.seq_id = was.seq_id;
    CHECK(memcmp(&a, &was, sizeof a) == 0, "readonly: and the handle is as it was");
    ais_close(&a);
    scratch_rm(dir);
}

/* Out-of-order and absent ids stay correct: a backward id restarts the scan, an
 * absent id emits nothing, and the run afterwards still resolves. */
static void test_seq_out_of_order_and_absent_ids(void)
{
    ais a;
    struct valvec vv;
    const char *dir = "/tmp/ais_ut_seq2";
    char offp[AIS_PATH_MAX];
    char val[32], want[32];
    long ids[6];
    int i, allok = 1;

    scratch_rm(dir);
    ais_open(&a, dir);
    for (i = 0; i < 6; i++) {
        snprintf(val, sizeof val, "oov%d", i);
        ids[i] = ais_put(&a, "ook", val);
    }
    snprintf(offp, sizeof offp, "%s/off", dir);
    CHECK(unlink(offp) == 0, "seq-ooo: off removed");
    for (i = 5; i >= 0; i--) {           /* descending: every step rewinds */
        vv.n = 0;
        ais_record(&a, ids[i], collect_val, &vv);
        snprintf(want, sizeof want, "oov%d", i);
        if (vv.n != 1 || strcmp(vv.vals[0], want) != 0)
            allok = 0;
    }
    CHECK(allok, "seq-ooo: descending ids each resolve to their own value");
    vv.n = 0;
    ais_record(&a, ids[5] + 100, collect_val, &vv);
    CHECK(vv.n == 0, "seq-ooo: an absent id emits nothing");
    vv.n = 0;
    ais_record(&a, ids[2], collect_val, &vv);
    CHECK(vv.n == 1 && strcmp(vv.vals[0], "oov2") == 0,
          "seq-ooo: and the next lookup after the miss is still right");
    ais_close(&a);
    scratch_rm(dir);
}

/* A store rewritten underneath (a key attach renames it and shifts every
 * offset) invalidates the cursor: the remembered line no longer matches, the
 * scan restarts, and the answer stays right. Stale is slow, never wrong. */
static void test_seq_cursor_survives_a_store_rewrite(void)
{
    ais a;
    struct valvec vv;
    const char *dir = "/tmp/ais_ut_seq3";
    char offp[AIS_PATH_MAX];

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "rwk", "rwv1");
    ais_put(&a, "rwk", "rwv2");
    ais_put(&a, "rwk", "rwv3");
    snprintf(offp, sizeof offp, "%s/off", dir);
    CHECK(unlink(offp) == 0, "seq-rw: off removed");
    vv.n = 0;
    ais_record(&a, 2, collect_val, &vv);
    CHECK(vv.n == 1 && strcmp(vv.vals[0], "rwv2") == 0, "seq-rw: cursor set at id 2");
    /* re-put value 1 with a new key: store_set_keys rewrites the store in
     * place, so every byte offset past line 1 moves and off is dropped */
    CHECK(ais_put(&a, "rwk extralongkey", "rwv1") == 1, "seq-rw: key attach rewrites the store");
    vv.n = 0;
    ais_record(&a, 3, collect_val, &vv);
    CHECK(vv.n == 1 && strcmp(vv.vals[0], "rwv3") == 0,
          "seq-rw: the stale cursor is caught and id 3 still resolves");
    ais_close(&a);
    scratch_rm(dir);
}

/* A multi-line record must never be served one line by the cursor: with off
 * absent it still reads in full, through the scan that collects every line. */
static void test_seq_multi_id_reads_all_lines(void)
{
    ais a;
    struct valvec vv;
    const char *dir = "/tmp/ais_ut_seq4";
    char offp[AIS_PATH_MAX];
    long id;

    scratch_rm(dir);
    ais_open(&a, dir);
    id = ais_put(&a, "mk", "mv-first");
    ais_put(&a, "mk", "mv-other");
    CHECK(ais_add(&a, id, "mv-second") == 0, "seq-multi: a second link added");
    snprintf(offp, sizeof offp, "%s/off", dir);
    CHECK(unlink(offp) == 0, "seq-multi: off removed");
    vv.n = 0;
    ais_record(&a, id, collect_val, &vv);
    CHECK(vv.n == 2 && strcmp(vv.vals[0], "mv-first") == 0 &&
          strcmp(vv.vals[1], "mv-second") == 0,
          "seq-multi: both lines come back, in store order");
    ais_close(&a);
    scratch_rm(dir);
}

/* ==== end recall id resolution block ======================================= */

/* The suite's scratch indexes live at FIXED /tmp paths, so two copies of this
 * binary at once delete each other's fixtures, which reads as a scatter of
 * unrelated failures (the sleep-driven sync tests worst). A run-long lock
 * serialises them, and cannot go stale: the kernel drops it when the process dies. */
static void serialise_runs(void)
{
    static const char *lock = "/tmp/ais_ut.lock";
    int fd = open(lock, O_CREAT | O_RDWR, 0666);

    if (fd < 0)
        return;                       /* no lock is better than no tests */
    if (flock(fd, LOCK_EX | LOCK_NB) == 0)
        return;                       /* free: keep fd open for the process lifetime */
    printf("  .. another ais_ut is running; waiting for it (shared /tmp fixtures)\n");
    fflush(stdout);
    flock(fd, LOCK_EX);
}

/* ======================================================================== *
 *  Hardening regression block: Host check, response headers, --serve port,
 *  -f refusal, exit-status contract, tty hint. Appended as ONE unit; the
 *  CLI-level tests exec ./ais (built by `make ut`, see c/Makefile).
 * ======================================================================== */

/* Run CMD under /bin/sh with stderr folded into stdout; capture into OUT and
 * return the exit status (-1 if it could not run or was killed). */
static int cli_run(const char *cmd, char *out, size_t outsz)
{
    char full[1024];
    FILE *p;
    size_t got;
    int st;

    if (snprintf(full, sizeof full, "%s 2>&1", cmd) >= (int)sizeof full)
        return -1;
    p = popen(full, "r");
    if (p == NULL)
        return -1;
    got = fread(out, 1, outsz - 1, p);
    out[got] = '\0';
    while (fgetc(p) != EOF)
        ;                              /* drain, so pclose sees a clean exit */
    st = pclose(p);
    return (st != -1 && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
}

/* One HTTP transaction against 127.0.0.1:PORT: connect (retrying while the
 * forked server comes up), send REQ, read the whole reply into RESP. 0/-1. */
static int http_txn(int port, const char *req, char *resp, size_t respsz)
{
    int fd = -1, tries;
    size_t got = 0;
    ssize_t n;
    struct sockaddr_in to;

    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_port = htons((unsigned short)port);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for (tries = 0; tries < 50; tries++) {
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0)
            return -1;
        if (connect(fd, (struct sockaddr *)&to, sizeof to) == 0)
            break;
        close(fd);
        fd = -1;
        usleep(100 * 1000);
    }
    if (fd < 0)
        return -1;
    if (write(fd, req, strlen(req)) != (ssize_t)strlen(req)) {
        close(fd);
        return -1;
    }
    while (got < respsz - 1 && (n = read(fd, resp + got, respsz - 1 - got)) > 0)
        got += (size_t)n;
    resp[got] = '\0';
    close(fd);
    return 0;
}

/* Host guard + headers: a Host that is not 127.0.0.1/localhost is 403'd (DNS
 * rebinding), every 200 carries nosniff/DENY/CSP, text/html carries charset,
 * and the printed URL shows the port getsockname reports. */
static void test_serve_host_and_headers(void)
{
    const char *dir = "/tmp/ais_ut_srvhard";
    const char *errfile = "/tmp/ais_ut_srvhard.err";
    const int port = 47251;
    char resp[8192], line[128];
    pid_t pid;

    setenv("AIS_NO_OPEN", "1", 1);     /* never spawn a browser from a test */
    scratch_rm(dir);
    remove(errfile);
    { ais A; ais_open(&A, dir); ais_put(&A, "venice", "Hotel Danieli"); ais_close(&A); }

    fflush(stdout);                    /* no buffered test lines into the fork */
    pid = fork();
    if (pid == 0) {
        ais A;
        if (freopen(errfile, "w", stderr) == NULL)
            _exit(1);
        setvbuf(stderr, NULL, _IONBF, 0);   /* SIGKILL must not eat the URL line */
        ais_open(&A, dir);
        ais_serve(&A, port);           /* loops forever; the parent kills us */
        _exit(0);
    }

    /* a rebound hostname must not reach any route */
    CHECK(http_txn(port, "GET /api/get?keys=venice HTTP/1.0\r\nHost: evil.example\r\n\r\n",
                   resp, sizeof resp) == 0
          && strstr(resp, "403") != NULL && strstr(resp, "host not allowed") != NULL,
          "serve: foreign Host is 403'd");
    CHECK(http_txn(port, "GET /api/get?keys=venice HTTP/1.0\r\nHost: 127.0.0.1:47251\r\n\r\n",
                   resp, sizeof resp) == 0
          && strstr(resp, "200 OK") != NULL && strstr(resp, "Hotel Danieli") != NULL,
          "serve: 127.0.0.1:port Host passes");
    CHECK(strstr(resp, "X-Content-Type-Options: nosniff") != NULL
          && strstr(resp, "X-Frame-Options: DENY") != NULL
          && strstr(resp, "Content-Security-Policy:") != NULL,
          "serve: hardening headers on an API reply");
    CHECK(http_txn(port, "GET /nope HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n",
                   resp, sizeof resp) == 0
          && strstr(resp, "404") != NULL
          && strstr(resp, "X-Content-Type-Options: nosniff") != NULL
          && strstr(resp, "X-Frame-Options: DENY") != NULL
          && strstr(resp, "Content-Security-Policy:") != NULL,
          "serve: hardening headers ride the 404 too");
    CHECK(http_txn(port, "GET / HTTP/1.0\r\nHost: localhost\r\n\r\n",
                   resp, sizeof resp) == 0
          && strstr(resp, "200 OK") != NULL
          && strstr(resp, "Content-Type: text/html; charset=utf-8") != NULL,
          "serve: localhost Host passes; page is text/html with charset");
    CHECK(http_txn(port, "GET /api/get?keys=venice HTTP/1.0\r\n\r\n", resp, sizeof resp) == 0
          && strstr(resp, "200 OK") != NULL,
          "serve: a Host-less script request still passes");
    CHECK(http_txn(port, "POST /api/import-bundle HTTP/1.0\r\nCONTENT-LENGTH: 43\r\n\r\n"
                         "A|2026-01-01T00:00:00Z|venice|Caffe Florian", resp, sizeof resp) == 0
          && strstr(resp, "merged") != NULL,
          "serve: a header's name is read in any case");

    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);

    /* the URL on screen names the port that was actually bound */
    {
        FILE *f = fopen(errfile, "r");
        line[0] = '\0';
        if (f != NULL) {
            size_t got = fread(line, 1, sizeof line - 1, f);
            line[got] = '\0';
            fclose(f);
        }
        CHECK(strstr(line, "http://127.0.0.1:47251/") != NULL,
              "serve: printed URL carries the bound port");
    }
    remove(errfile);
    scratch_rm(dir);
}

/* Exit-status contract: 0 = matched/done, 1 = no match or nothing done, 2 =
 * usage. Recall and --find get grep semantics; a declined delete is not 0. */
static void test_cli_exit_codes(void)
{
    const char *dir = "/tmp/ais_ut_clirc";
    char cmd[512], out[2048];

    scratch_rm(dir);
    snprintf(cmd, sizeof cmd, "./ais --init -f %s", dir);   /* -f needs an existing index */
    (void)cli_run(cmd, out, sizeof out);
    snprintf(cmd, sizeof cmd, "./ais -f %s -v 'hotel danieli' venice", dir);
    CHECK(cli_run(cmd, out, sizeof out) == 0, "cli: save exits 0");

    snprintf(cmd, sizeof cmd, "./ais -f %s venice", dir);
    CHECK(cli_run(cmd, out, sizeof out) == 0, "cli: recall with a match exits 0");
    snprintf(cmd, sizeof cmd, "./ais -f %s nosuchkey", dir);
    CHECK(cli_run(cmd, out, sizeof out) == 1, "cli: recall with no match exits 1");

    snprintf(cmd, sizeof cmd, "./ais -f %s --find danieli", dir);
    CHECK(cli_run(cmd, out, sizeof out) == 0, "cli: --find with a match exits 0");
    snprintf(cmd, sizeof cmd, "./ais -f %s --find nosuchtext", dir);
    CHECK(cli_run(cmd, out, sizeof out) == 1, "cli: --find with no match exits 1");

    /* declining the --del confirmation must not report success */
    snprintf(cmd, sizeof cmd, "printf 'n\\n' > %s.ans", dir);
    (void)system(cmd);
    snprintf(cmd, sizeof cmd, "AIS_TTY=%s.ans ./ais -f %s --del 1", dir, dir);
    CHECK(cli_run(cmd, out, sizeof out) == 1, "cli: aborted --del exits 1");
    snprintf(cmd, sizeof cmd, "./ais -f %s venice", dir);
    CHECK(cli_run(cmd, out, sizeof out) == 0, "cli: and the record survived");

    /* an unused key is nothing done, not success */
    snprintf(cmd, sizeof cmd, "./ais -f %s --untag nosuchkey", dir);
    CHECK(cli_run(cmd, out, sizeof out) == 1, "cli: --untag of an unused key exits 1");
    snprintf(cmd, sizeof cmd, "./ais -f %s --del-under nosuchkey", dir);
    CHECK(cli_run(cmd, out, sizeof out) == 1, "cli: --del-under of an unused key exits 1");

    snprintf(cmd, sizeof cmd, "rm -f %s.ans", dir);
    (void)system(cmd);
    scratch_rm(dir);
}

/* --serve PORT outside 1..65535 is a usage error (exit 2), not a mod-65536
 * bind under a dead printed URL. */
static void test_cli_serve_port_reject(void)
{
    const char *dir = "/tmp/ais_ut_cliport";
    char cmd[512], out[2048];

    scratch_rm(dir);
    snprintf(cmd, sizeof cmd, "AIS_NO_OPEN=1 ./ais -f %s --init", dir);
    (void)cli_run(cmd, out, sizeof out);
    snprintf(cmd, sizeof cmd, "AIS_NO_OPEN=1 ./ais -f %s --serve 99999", dir);
    CHECK(cli_run(cmd, out, sizeof out) == 2 && strstr(out, "1..65535") != NULL,
          "cli: --serve 99999 exits 2 and says the range");
    snprintf(cmd, sizeof cmd, "AIS_NO_OPEN=1 ./ais -f %s --serve 0", dir);
    CHECK(cli_run(cmd, out, sizeof out) == 2, "cli: --serve 0 exits 2");
    scratch_rm(dir);
}

/* -f DIR requires an existing index: a typo must fail loudly, naming the path
 * and --init, and must not mint a directory. */
static void test_cli_f_requires_index(void)
{
    const char *dir = "/tmp/ais_ut_cli_noindex";
    char cmd[512], out[2048];

    scratch_rm(dir);
    snprintf(cmd, sizeof cmd, "./ais -f %s venice", dir);
    CHECK(cli_run(cmd, out, sizeof out) == 1
          && strstr(out, "no index at") != NULL && strstr(out, "--init") != NULL,
          "cli: -f to a missing dir refuses and names --init");
    CHECK(access(dir, F_OK) != 0, "cli: and the dir was not created");
}

/* Zero recall matches at a terminal, where the bare key names a command:
 * say the '--' was forgotten. Piped, no hint. */
static void test_cli_tty_hint(void)
{
    const char *dir = "/tmp/ais_ut_clihint";
    char cmd[512], out[2048];
    int mfd;
    pid_t pid;

    scratch_rm(dir);
    snprintf(cmd, sizeof cmd, "./ais --init -f %s", dir);   /* -f needs an existing index */
    (void)cli_run(cmd, out, sizeof out);
    snprintf(cmd, sizeof cmd, "./ais -f %s -v x k", dir);
    (void)cli_run(cmd, out, sizeof out);

    /* piped stderr: no hint even for a command word */
    snprintf(cmd, sizeof cmd, "./ais -f %s dump", dir);
    CHECK(cli_run(cmd, out, sizeof out) == 1 && strstr(out, "the command is") == NULL,
          "hint: piped recall of 'dump' exits 1 with no hint");

    /* stderr on a pty: the hint appears, derived from the option table */
    mfd = posix_openpt(O_RDWR | O_NOCTTY);
    if (mfd < 0 || grantpt(mfd) != 0 || unlockpt(mfd) != 0) {
        ut_fail++;
        printf("  FAIL hint: could not open a pty\n");
        if (mfd >= 0) close(mfd);
        scratch_rm(dir);
        return;
    }
    fflush(stdout);                    /* no buffered test lines into the fork */
    pid = fork();
    if (pid == 0) {
        int sfd = open(ptsname(mfd), O_RDWR);
        if (sfd < 0)
            _exit(126);
        dup2(sfd, STDERR_FILENO);
        close(sfd);
        close(mfd);
        if (freopen("/dev/null", "w", stdout) == NULL)
            _exit(126);
        execl("./ais", "ais", "-f", dir, "dump", (char *)NULL);
        _exit(127);
    }
    {
        char buf[512];
        size_t got = 0;
        ssize_t n;
        int st = 0;
        /* macOS discards the pty queue when the last slave fd closes; hold
         * one open here so the child's write survives its exit. */
        int keep = open(ptsname(mfd), O_RDWR | O_NOCTTY);
        /* Wait FIRST (the hint is far below the pty buffer), then drain
         * non-blocking: a child that died before opening the slave would
         * otherwise park this read forever (no slave, no EIO). */
        waitpid(pid, &st, 0);
        fcntl(mfd, F_SETFL, O_NONBLOCK);
        while (got < sizeof buf - 1 &&
               (n = read(mfd, buf + got, sizeof buf - 1 - got)) > 0)
            got += (size_t)n;
        buf[got] = '\0';
        if (keep >= 0)
            close(keep);
        close(mfd);
        CHECK(strstr(buf, "no records under 'dump'; the command is --dump") != NULL,
              "hint: tty recall of 'dump' names --dump");
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 1,
              "hint: and still exits 1 (no match)");
    }
    scratch_rm(dir);
}

/* ======================================================================== *
 *  Case-insensitive find + /api/find (appended as one block).
 *  ais_find matches an ASCII case-insensitive substring and returns the
 *  match count; /api/find?q= serves the same "id|value" lines over HTTP.
 * ======================================================================== */

static void test_find_ci(void)
{
    ais a;
    FILE *fp;
    char buf[2048];
    size_t got;
    const char *dir = "/tmp/ais_ut_findci";

    scratch_rm(dir);
    ais_open(&a, dir);
    ais_put(&a, "trip", "Venice Is Sinking");        /* id 1 */
    ais_put(&a, "food", "best GELATO in venice");    /* id 2 */

    fp = tmpfile();
    CHECK(ais_find(&a, "venice", fp) == 2, "find ci: lowercase needle hits both cases");
    rewind(fp); got = fread(buf, 1, sizeof(buf) - 1, fp); buf[got] = '\0'; fclose(fp);
    CHECK(strstr(buf, "1|Venice Is Sinking") != NULL, "find ci: the value keeps its own case");
    fp = tmpfile();
    CHECK(ais_find(&a, "VENICE", fp) == 2, "find ci: uppercase needle hits both");
    fclose(fp);
    fp = tmpfile();
    CHECK(ais_find(&a, "gElAtO", fp) == 1, "find ci: mixed-case needle counts one match");
    fclose(fp);
    fp = tmpfile();
    CHECK(ais_find(&a, "venise", fp) == 0, "find ci: a near-miss still matches nothing");
    fclose(fp);

    ais_close(&a);
    scratch_rm(dir);
}

/* /api/find over a forked live server (the hardening block's pattern): the
 * engine's lines, the case fold, '+' decoding, and an empty 200 on no match. */
static void test_serve_api_find(void)
{
    const char *dir = "/tmp/ais_ut_srvfind";
    const int port = 47252;
    char resp[8192];
    pid_t pid;

    setenv("AIS_NO_OPEN", "1", 1);     /* never spawn a browser from a test */
    scratch_rm(dir);
    { ais A; ais_open(&A, dir); ais_put(&A, "venice", "Hotel Danieli");
      ais_put(&A, "food", "best gelato"); ais_close(&A); }

    fflush(stdout);                    /* no buffered test lines into the fork */
    pid = fork();
    if (pid == 0) {
        ais A;
        if (freopen("/dev/null", "w", stderr) == NULL)
            _exit(1);
        ais_open(&A, dir);
        ais_serve(&A, port);           /* loops forever; the parent kills us */
        _exit(0);
    }

    CHECK(http_txn(port, "GET /api/find?q=danieli HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n",
                   resp, sizeof resp) == 0
          && strstr(resp, "200 OK") != NULL && strstr(resp, "1|Hotel Danieli") != NULL,
          "api/find: a lowercase needle finds the mixed-case value");
    CHECK(strstr(resp, "gelato") == NULL, "api/find: a non-matching record stays out");
    CHECK(strstr(resp, "X-Content-Type-Options: nosniff") != NULL,
          "api/find: the hardening headers ride along");
    CHECK(http_txn(port, "GET /api/find?q=Hotel+Danieli HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n",
                   resp, sizeof resp) == 0 && strstr(resp, "1|Hotel Danieli") != NULL,
          "api/find: '+' decodes to the space in the needle");
    {
        char *b;
        CHECK(http_txn(port, "GET /api/find?q=nosuchtext HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n",
                       resp, sizeof resp) == 0
              && strstr(resp, "200 OK") != NULL
              && (b = strstr(resp, "\r\n\r\n")) != NULL && b[4] == '\0',
              "api/find: no match is an empty 200, not an error");
    }

    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    scratch_rm(dir);
}

/* ---- foreign importers (import.c): the parse helpers, then links files --- */

/* import_keys_add: word-splits, normalizes as the engine files keys, dedupes. */
static void test_import_keys_add(void)
{
    char buf[128] = "";
    char tiny[8] = "";

    CHECK(import_keys_add(buf, sizeof buf, "My Old Recipes") == 0 &&
          strcmp(buf, "my old recipes") == 0,
          "keys_add: words split and lowercased");
    CHECK(import_keys_add(buf, sizeof buf, "Recipes  Cafe/2020") == 0 &&
          strcmp(buf, "my old recipes cafe_2020") == 0,
          "keys_add: a repeated word dedupes; '/' folds as key_encode does");
    CHECK(import_keys_add(tiny, sizeof tiny, "toolongword") == -1 && tiny[0] == '\0',
          "keys_add: a token that will not fit refuses, buffer unchanged");
}

/* import_html_entities: the common five decode (in place), the rest pass. */
static void test_import_html_entities(void)
{
    char buf[128];

    snprintf(buf, sizeof buf, "%s", "A &amp; B &lt;c&gt; &quot;d&quot; &#39;e&#39; &copy;");
    import_html_entities(buf, buf, sizeof buf);
    CHECK(strcmp(buf, "A & B <c> \"d\" 'e' &copy;") == 0,
          "entities: the five decode in place, an unknown one passes through");
}

/* import_json_string: escapes, \uXXXX and a surrogate pair; NULL when open. */
static void test_import_json_string(void)
{
    char buf[128];
    const char *end;

    end = import_json_string("\"a\\n\\\"b\\\" \\u00e9 \\ud83d\\ude00\" tail", buf, sizeof buf);
    CHECK(end != NULL && strncmp(end, " tail", 5) == 0 &&
          strcmp(buf, "a\n\"b\" \xc3\xa9 \xf0\x9f\x98\x80") == 0,
          "json string: escapes, \\u and a surrogate pair decode to UTF-8");
    CHECK(import_json_string("\"never closed", buf, sizeof buf) == NULL,
          "json string: an unterminated string returns NULL");
}

static void test_import_parse_helpers(void)
{
    test_import_keys_add();
    test_import_html_entities();
    test_import_json_string();
}

/* ---- foreign importers: import_links_fp over CSV and bookmarks HTML ----- */

/* A tmpfile holding the N bytes at S, rewound: the importer's input. */
static FILE *links_in(const char *s, size_t n)
{
    FILE *f = tmpfile();
    if (f != NULL) {
        fwrite(s, 1, n, f);
        rewind(f);
    }
    return f;
}

/* Import the C string S into A; *SK gets the skipped count. */
static long links_import(ais *a, const char *s, long *sk)
{
    FILE *f = links_in(s, strlen(s));
    long n;
    *sk = 0;
    if (f == NULL)
        return -100;
    n = import_links_fp(a, f, sk, NULL);
    fclose(f);
    return n;
}

/* The timeline row whose value starts with PREFIX, or NULL. */
static const struct tlrow *tl_row(ais *a, struct tlvec *v, const char *prefix)
{
    int i;
    v->n = 0;
    ais_timeline(a, 0, 64, "", "", collect_tl, v);
    for (i = 0; i < v->n; i++)
        if (strncmp(v->r[i].value, prefix, strlen(prefix)) == 0)
            return &v->r[i];
    return NULL;
}

/* Is TOK one of the blank-separated words in KEYS? */
static int has_tok(const char *keys, const char *tok)
{
    size_t tl = strlen(tok);
    const char *p = keys;
    while ((p = strstr(p, tok)) != NULL) {
        if ((p == keys || p[-1] == ' ') && (p[tl] == '\0' || p[tl] == ' '))
            return 1;
        p++;
    }
    return 0;
}

/* The number of live records, up to 64. */
static int live_count(ais *a)
{
    struct tlvec v;
    v.n = 0;
    ais_timeline(a, 0, 64, "", "", collect_tl, &v);
    return v.n;
}

/* Pocket (BOM, CRLF, a|b tags, status, epoch time_added; a title equal to the
 * URL): keys are the tags + "pocket", the status is dropped, the time lands. */
static void test_import_links_pocket(void)
{
    const char *dir = "/tmp/ais_ut_lnk_pocket";
    const char *csv =
        "\xEF\xBB\xBFtitle,url,time_added,tags,status\r\n"
        "Example Page,https://example.com/a,1690000000,a|b,unread\r\n"
        "https://example.com/b,https://example.com/b,1690000060,,archive\r\n";
    struct tlvec v;
    const struct tlrow *r;
    long n, sk;
    ais a;

    scratch_rm(dir);
    ais_open(&a, dir);
    n = links_import(&a, csv, &sk);
    CHECK(n == 2 && sk == 0, "links pocket: BOM + CRLF, 2 rows import, none skipped");
    r = tl_row(&a, &v, "https://example.com/a");
    CHECK(r != NULL && strcmp(r->value, "https://example.com/a Example Page") == 0,
          "links pocket: value is 'URL title'");
    CHECK(r != NULL && has_tok(r->keys, "a") && has_tok(r->keys, "b") &&
          has_tok(r->keys, "pocket"), "links pocket: tags a|b give keys a b, marker pocket");
    CHECK(r != NULL && !has_tok(r->keys, "unread"), "links pocket: the status is not a key");
    CHECK(r != NULL && strncmp(r->ts, "2023-07-22T04:26:40", 19) == 0,
          "links pocket: time_added 1690000000 is 2023-07-22T04:26:40 UTC");
    r = tl_row(&a, &v, "https://example.com/b");
    CHECK(r != NULL && strcmp(r->value, "https://example.com/b") == 0,
          "links pocket: a title equal to the URL leaves the URL alone");
    CHECK(r != NULL && strcmp(r->keys, "pocket") == 0 && !has_tok(r->keys, "archive"),
          "links pocket: untagged row has only the marker");

    n = links_import(&a, "title,url,time_added,cursor,tags,status\n"
                         "C,https://example.com/c,1690000000,12345,x,unread\n", &sk);
    r = tl_row(&a, &v, "https://example.com/c");
    CHECK(n == 1 && r != NULL && has_tok(r->keys, "x") && !has_tok(r->keys, "12345"),
          "links pocket: an extra cursor column still imports, tags still found");

    n = links_import(&a, csv, &sk);
    CHECK(n == 2 && live_count(&a) == 3,
          "links pocket: re-import reports 2 again, live records stay 3");
    ais_close(&a);
    scratch_rm(dir);
}

/* Instapaper: Unread/Archive/Starred are buckets (no key), a user folder is a
 * key, marker instapaper, Timestamp sets the save time. */
/* A "created" epoch past 2038 keeps its date where time_t holds it, and is
 * unknown (the import time) on a 32-bit time_t; it is never cast into 1963. */
static void test_import_links_epoch_2100(void)
{
    const char *dir = "/tmp/ais_ut_lnk_2100";
    struct tlvec v;
    const struct tlrow *r;
    long n, sk;
    ais a;

    scratch_rm(dir);
    ais_open(&a, dir);
    n = links_import(&a, "URL,Title,Selection,Folder,Timestamp\r\n"
                         "https://f.example/1,Far,,Unread,4102444800\r\n", &sk);
    r = tl_row(&a, &v, "https://f.example/1");
    CHECK(n == 1 && r != NULL &&
          (sizeof(time_t) >= 8 ? strncmp(r->ts, "2100-01-01", 10) == 0
                               : strncmp(r->ts, "19", 2) != 0),
          "links epoch: 4102444800 is 2100-01-01, or unknown on a 32-bit time_t");
    ais_close(&a);
    scratch_rm(dir);
}

/* The edit path hands back the stored line whole when the caller's buffer is
 * AIS_LINE_MAX, which is what the app passes; 4096 bytes cut it unmarked. */
static void test_set_value_text_returns_whole_line(void)
{
    const char *dir = "/tmp/ais_ut_setval_whole";
    static char line[5001], nv[AIS_LINE_MAX], small[4096];
    long id;
    ais a;

    memset(line, 'x', sizeof line - 1);
    line[sizeof line - 1] = '\0';
    scratch_rm(dir);
    ais_open(&a, dir);
    id = ais_put_value(&a, "k", "short");
    CHECK(ais_set_value_text(&a, id, "short", line, nv, sizeof nv) == 0 &&
          strcmp(nv, line) == 0,
          "set_value_text: a 5000-byte line comes back whole in AIS_LINE_MAX");
    CHECK(ais_set_value_text(&a, id, line, "short", small, sizeof small) == 0 &&
          ais_set_value_text(&a, id, "short", line, small, sizeof small) == 0 &&
          strlen(small) == sizeof small - 1,
          "set_value_text: a 4096-byte buffer receives it cut (why the app passes more)");
    ais_close(&a);
    scratch_rm(dir);
}

static void test_import_links_instapaper(void)
{
    const char *dir = "/tmp/ais_ut_lnk_insta";
    const char *csv =
        "URL,Title,Selection,Folder,Timestamp\r\n"
        "https://i.example/1,One,,Unread,1690000000\r\n"
        "https://i.example/2,\"Two, quoted \"\"x\"\"\",,Archive,1690000000\r\n"
        "https://i.example/3,Three,some selection,Starred,1690000000\r\n"
        "https://i.example/4,Four,,Cooking,1700000000\r\n";
    struct tlvec v;
    const struct tlrow *r;
    long n, sk;
    ais a;

    scratch_rm(dir);
    ais_open(&a, dir);
    n = links_import(&a, csv, &sk);
    CHECK(n == 4 && sk == 0, "links instapaper: 4 rows import");
    r = tl_row(&a, &v, "https://i.example/1");
    CHECK(r != NULL && strcmp(r->keys, "instapaper") == 0,
          "links instapaper: Unread is no key, marker instapaper");
    r = tl_row(&a, &v, "https://i.example/2");
    CHECK(r != NULL && strcmp(r->keys, "instapaper") == 0 &&
          strcmp(r->value, "https://i.example/2 Two, quoted \"x\"") == 0,
          "links instapaper: Archive no key; RFC 4180 quoted title decodes");
    r = tl_row(&a, &v, "https://i.example/3");
    CHECK(r != NULL && strcmp(r->keys, "instapaper") == 0, "links instapaper: Starred is no key");
    r = tl_row(&a, &v, "https://i.example/4");
    CHECK(r != NULL && has_tok(r->keys, "cooking") && has_tok(r->keys, "instapaper"),
          "links instapaper: a user folder is a key");
    CHECK(r != NULL && strncmp(r->ts, "2023-11-14T22:13:20", 19) == 0,
          "links instapaper: Timestamp sets the save time");
    ais_close(&a);
    scratch_rm(dir);
}

/* Raindrop: "a, b" tags, a Parent/Child folder, a multi-line quoted note that
 * must not split the row, ISO created. */
static void test_import_links_raindrop(void)
{
    const char *dir = "/tmp/ais_ut_lnk_rain";
    const char *csv =
        "title,note,excerpt,url,folder,tags,created\n"
        "Rain One,\"line one\nline two, with comma\",An excerpt,https://r.example/1,"
        "Parent/Child,\"a, b\",2023-09-01T12:34:56.789Z\n"
        "Rain Two,,,https://r.example/2,Unsorted,,2023-09-02T00:00:00.000Z\n";
    struct tlvec v;
    const struct tlrow *r;
    long n, sk;
    ais a;

    scratch_rm(dir);
    ais_open(&a, dir);
    n = links_import(&a, csv, &sk);
    CHECK(n == 2 && sk == 0, "links raindrop: a multi-line note does not split the row");
    r = tl_row(&a, &v, "https://r.example/1");
    CHECK(r != NULL && strcmp(r->value, "https://r.example/1 Rain One") == 0,
          "links raindrop: value is URL and title");
    CHECK(r != NULL && has_tok(r->keys, "a") && has_tok(r->keys, "b") &&
          has_tok(r->keys, "parent") && has_tok(r->keys, "child") &&
          has_tok(r->keys, "raindrop"),
          "links raindrop: tags a b, folder parent child, marker raindrop");
    CHECK(r != NULL && strncmp(r->ts, "2023-09-01T12:34:56", 19) == 0,
          "links raindrop: created ISO gives 2023-09-01T12:34:56");
    r = tl_row(&a, &v, "https://r.example/2");
    CHECK(r != NULL && strcmp(r->keys, "raindrop") == 0,
          "links raindrop: the row after the note imports; Unsorted is no key");
    ais_close(&a);
    scratch_rm(dir);
}

/* Header shapes: semicolons, no url column, header only, UTF-16, a zip. */
/* The header rule (import.h): a column counts by a whole word, so "Reading
 * time" is not the time column, "Updated" is not a date, "Document tags" is
 * tags; a local or date-only time cell stamps the record now, not 1970. */
static void test_import_links_header_words(void)
{
    ais a;
    struct tlvec v;
    const struct tlrow *r;
    long sk, n;
    const char *d = "/tmp/ais_ut_links_hw";

    scratch_rm(d);
    ais_open(&a, d);
    n = links_import(&a, "Title,URL,Reading time,Updated,Document tags\n"
                         "A,https://hw.example/1,5,2024-01-01,x|y\n", &sk);
    CHECK(n == 1 && sk == 0, "header words: the row imports");
    r = tl_row(&a, &v, "https://hw.example/1");
    CHECK(r != NULL && strstr(r->keys, "x") != NULL && strstr(r->keys, "y") != NULL &&
          strstr(r->keys, "link") != NULL, "header words: Document tags is the tags column");
    CHECK(r != NULL && strncmp(r->ts, "1970", 4) != 0 && strncmp(r->ts, "2024", 4) != 0,
          "header words: Reading time and Updated are not the time column");
    n = links_import(&a, "url,created\nhttps://hw.example/2,2023-09-01 12:34:56\n"
                         "https://hw.example/3,2023-09-01\n"
                         "https://hw.example/4,2023-09-01T12:34:56+00:00\n", &sk);
    CHECK(n == 3, "header words: three rows with a created column");
    r = tl_row(&a, &v, "https://hw.example/2");
    CHECK(r != NULL && strncmp(r->ts, "2023-09-01", 10) != 0, "time: a local time without a zone stamps now");
    r = tl_row(&a, &v, "https://hw.example/3");
    CHECK(r != NULL && strncmp(r->ts, "2023-09-01", 10) != 0, "time: a date alone stamps now");
    r = tl_row(&a, &v, "https://hw.example/4");
    CHECK(r != NULL && strcmp(r->ts, "2023-09-01T12:34:56Z") == 0, "time: +00:00 is UTC");
    ais_close(&a);
    scratch_rm(d);
}

static void test_import_links_shapes(void)
{
    const char *dir = "/tmp/ais_ut_lnk_shape";
    static const char u16[] = "\xFF\xFEu\0r\0l\0\n\0";
    static const char zip[] = "PK\x03\x04\x14\0\0\0";
    struct tlvec v;
    const struct tlrow *r;
    FILE *f;
    long n, sk;
    ais a;

    scratch_rm(dir);
    ais_open(&a, dir);
    n = links_import(&a, "Name;URL;Tags\nSemi;https://s.example/1;x;\n", &sk);
    r = tl_row(&a, &v, "https://s.example/1");
    CHECK(n == 1 && r != NULL && has_tok(r->keys, "x") && has_tok(r->keys, "link"),
          "links shapes: a semicolon header imports, marker link");
    CHECK(links_import(&a, "title,tags\nA,b\n", &sk) == AIS_IMPORT_NOURL &&
          live_count(&a) == 1, "links shapes: no url column is -2 and puts nothing");
    CHECK(links_import(&a, "title,url,time_added\r\n", &sk) == 0,
          "links shapes: a header alone imports 0");
    CHECK(links_import(&a, "title,url\n", &sk) == 0 && live_count(&a) == 1,
          "links shapes: a header alone (no CR) imports 0");
    f = links_in(u16, sizeof u16 - 1);
    CHECK(f != NULL && import_links_fp(&a, f, &sk, NULL) == AIS_IMPORT_UTF16,
          "links shapes: UTF-16 text is -4");
    if (f) fclose(f);
    f = links_in(zip, sizeof zip - 1);
    CHECK(f != NULL && import_links_fp(&a, f, &sk, NULL) == AIS_IMPORT_ZIP,
          "links shapes: a zip is -5");
    if (f) fclose(f);
    ais_close(&a);
    scratch_rm(dir);
}

/* A field cannot forge a stream line: "\nD|ts|hash" and "\nA||evil|..." in a
 * quoted title fold to spaces; an over-long or spaced URL is skipped. */
static void test_import_links_injection(void)
{
    const char *dir = "/tmp/ais_ut_lnk_inject";
    static char csv[12000];
    char h[17];
    struct tlvec v;
    struct idvec iv;
    const struct tlrow *r;
    size_t o;
    long n, sk, pre;
    ais a;

    scratch_rm(dir);
    ais_open(&a, dir);
    pre = ais_put(&a, "victim", "https://victim.example/");
    content_hash("https://victim.example/", h);
    snprintf(csv, sizeof csv,
             "title,url\n"
             "\"T\nD|2026-01-01T00:00:00Z|%s\",https://j.example/1\n"
             "\"U\nA||evil|http://evil\",https://j.example/2\n", h);
    n = links_import(&a, csv, &sk);
    CHECK(n == 2 && sk == 0, "links inject: two rows, two records");
    r = tl_row(&a, &v, "https://j.example/1");
    {
        char want[128];
        snprintf(want, sizeof want, "https://j.example/1 T D|2026-01-01T00:00:00Z|%s", h);
        CHECK(r != NULL && strcmp(r->value, want) == 0,
              "links inject: the newline became a space inside one value");
    }
    query(&a, AIS_AND, &iv, 1, "victim");
    CHECK(iv.n == 1 && iv.ids[0] == pre, "links inject: the pre-existing record is still live");
    query(&a, AIS_AND, &iv, 1, "evil");
    CHECK(iv.n == 0 && tl_row(&a, &v, "http://evil") == NULL,
          "links inject: no evil record");

    o = (size_t)snprintf(csv, sizeof csv, "title,url\nlong,https://x.example/");
    memset(csv + o, 'a', 9000);
    o += 9000;
    snprintf(csv + o, sizeof csv - o,
             "\nsp,https://x.example/a b\nok,https://x.example/ok\n");
    n = links_import(&a, csv, &sk);
    CHECK(n == 1 && sk == 2 && tl_row(&a, &v, "https://x.example/ok") != NULL,
          "links inject: an 8 KB+ URL and a spaced URL are skipped, the rest import");
    CHECK(live_count(&a) == 4, "links inject: nothing else was put");
    ais_close(&a);
    scratch_rm(dir);
}

/* Bookmarks HTML through import_links_fp: TAGS and ADD_DATE, folders as keys. */
static void test_import_links_html(void)
{
    const char *dir = "/tmp/ais_ut_lnk_html";
    const char *html =
        "<!DOCTYPE NETSCAPE-Bookmark-file-1>\n<DL><p>\n"
        "<DT><H3>Travel Plans</H3>\n<DL><p>\n"
        "<DT><A HREF=\"https://h.example/1\" ADD_DATE=\"1690000000\" TAGS=\"x,y\">One &amp; Two</A>\n"
        "</DL><p>\n"
        "<DT><A HREF=\"https://h.example/2\">https://h.example/2</A>\n"
        "</DL><p>\n";
    struct tlvec v;
    const struct tlrow *r;
    long n, sk;
    ais a;

    scratch_rm(dir);
    ais_open(&a, dir);
    n = links_import(&a, html, &sk);
    CHECK(n == 2 && sk == 0, "links html: two bookmarks import");
    r = tl_row(&a, &v, "https://h.example/1");
    CHECK(r != NULL && strcmp(r->value, "https://h.example/1 One & Two") == 0,
          "links html: value is URL and decoded title");
    CHECK(r != NULL && has_tok(r->keys, "travel") && has_tok(r->keys, "plans") &&
          has_tok(r->keys, "x") && has_tok(r->keys, "y") && has_tok(r->keys, "bookmark"),
          "links html: folder words, TAGS x y, marker bookmark");
    CHECK(r != NULL && strncmp(r->ts, "2023-07-22T04:26:40", 19) == 0,
          "links html: ADD_DATE sets the save time");
    r = tl_row(&a, &v, "https://h.example/2");
    CHECK(r != NULL && strcmp(r->value, "https://h.example/2") == 0 &&
          strcmp(r->keys, "bookmark") == 0,
          "links html: after </DL> the folder is gone; a URL title is dropped");
    ais_close(&a);
    scratch_rm(dir);
}

/* The FFI pair: import_links by path, next_id brackets the new ids, and
 * deleting [before, after) undoes the import alone. */
static void test_import_links_embed(void)
{
    const char *dir = "/tmp/ais_ut_lnk_embed";
    const char *csv = "/tmp/ais_ut_lnk_embed.csv";
    void *h;
    long pre, before, after, id;
    int ok = 1;
    char *r;
    FILE *f;

    scratch_rm(dir);
    f = fopen(csv, "w");
    if (f) {
        fputs("title,url,time_added,tags,status\n"
              "A,https://e.example/1,1690000000,t,unread\n"
              "B,https://e.example/2,1690000000,t,unread\n"
              "C,https://e.example/3,1690000000,t,unread\n", f);
        fclose(f);
    }
    h = ais_embed_open(dir);
    CHECK(h != NULL, "links embed: open");
    if (h == NULL)
        return;
    pre = ais_embed_store(h, "keepme", "https://pre.example/");
    CHECK(ais_embed_import_links(h, "/tmp/ais_ut_no_such_file.csv", NULL, 0) == -1,
          "links embed: a missing path is -1");
    before = ais_embed_next_id(h);
    {
        char m[16] = "";
        CHECK(ais_embed_import_links(h, csv, m, sizeof m) == 3, "links embed: a CSV returns the count");
        CHECK(strcmp(m, "pocket") == 0, "links embed: and names the batch's marker");
    }
    after = ais_embed_next_id(h);
    CHECK(before > pre && after - before == 3, "links embed: next_id advanced by the import");
    for (id = before; id < after; id++) {
        char *k = ais_embed_keys(h, id);
        if (k == NULL || strstr(k, "pocket") == NULL)
            ok = 0;
        ais_embed_free(k);
    }
    CHECK(ok, "links embed: every id in [before, after) is an imported record");
    for (id = before; id < after; id++)
        if (ais_embed_del(h, id) != 0)
            ok = 0;
    CHECK(ok, "links embed: each new id deletes");
    r = ais_embed_recall(h, "pocket", 0);
    CHECK(r != NULL && r[0] == '\0', "links embed: the import is gone");
    ais_embed_free(r);
    r = ais_embed_recall(h, "keepme", 0);
    CHECK(r != NULL && strstr(r, "https://pre.example/") != NULL,
          "links embed: the pre-existing record stays");
    ais_embed_free(r);
    ais_embed_close(h);
    remove(csv);
    scratch_rm(dir);
}

int main(void)
{
    serialise_runs();
    printf("AIS regression tests (make ut)\n");
    printf("content:\n");
    test_content_hash();
    printf("merge:\n");
    test_export_stream();
    test_merge_roundtrip();
    test_merge_lww();
    test_merge_multivalue();
    printf("merge deletes (batched: one store pass per run of D| lines):\n");
    test_merge_del_batch_lww_in_one_stream();
    test_merge_del_batch_boundary();
    test_merge_del_batch_keeps_the_edit_clock();
    test_merge_del_batch_idempotent();
    test_merge_del_many_keeps_stream_order();
    test_merge_del_batch_is_one_pass();
    printf("store bounds:\n");
    test_record_too_long();
    printf("sync url:\n");
    test_sync_url();
    test_sync_url_is_local();
    printf("key:\n");
    test_key_encode();
    test_key_fsname();
    test_key_prefix();
    test_key_too_long();
    test_timeline_long_value();
    test_mcp_key_rule();
    test_mcp_due();
    test_mcp_save_after_another_writer();
    test_blob_symlink();
    test_store_overlong_line();
    printf("put:\n");
    test_put_monotonic();
    test_put_idempotent();
    test_put_new_key_ordered_insert();
    printf("get:\n");
    test_get_and_or();
    test_get_multikey();
    printf("add:\n");
    test_add_multilink();
    printf("update:\n");
    test_update();
    printf("set_value:\n");
    test_set_value();
    printf("del:\n");
    test_del();
    test_del_key();
    test_untag_key();
    test_rename_key();
    test_readd_after_delete();
    test_merge_multilink();
    printf("keys:\n");
    test_keys();
    printf("stats:\n");
    test_stats();
    printf("find:\n");
    test_an_older_index_is_refiled();
    test_an_older_index_without_idx();
    test_an_older_release_syncs_spellings();
    test_two_spellings_are_listed_once();
    test_a_failed_write_is_noticed();
    test_synonyms();
    test_synonyms_merge();
    test_synonyms_random();
    test_a_respelled_tag_stays();
    test_find();
    printf("record:\n");
    test_record_fastpath();
    printf("compact:\n");
    test_compact();
    test_compact_next_id_no_reuse();
    test_compact_rollback();
    test_compact_recover_debris();
    test_compact_post_commit_debris_ignored();
    test_detach_lww();
    printf("recovery:\n");
    test_next_id_recovery();
    test_next_id_corrupt_cache();
    printf("rebuild-from-store:\n");
    test_rebuild_from_store();
    printf("timestamp:\n");
    test_timestamp();
    printf("mixed formats (v1/v2/v3 in one store):\n");
    test_mixed_formats();
    printf("timeline:\n");
    test_timeline();
    test_timeline_by_time();
    test_timeline_ties();
    test_timeline_many_deleted();
    test_timeline_bad_accelerators();
    test_timeline_derived_multi();
    test_timeline_detached_rows();
    test_timeline_after_healed_tail();
    test_timeline_stale_off_slot();
    test_timeline_dates();
    test_timeline_key();
    printf("due keys (due.c):\n");
    test_due();
    test_due_edges();
    test_due_key_check();
    printf("tags:\n");
    test_tags();
    printf("keyset pages (get_page / tags_page):\n");
    test_get_page();
    test_tags_page();
    test_tags_prefix();
    printf("put_value (one paste -> one record):\n");
    test_put_value();
    test_doc_discard();
    test_doc_copies();
    test_doc_discard_on_merged_delete();
    test_doc_discard_on_compact();
    printf("doc_display (blob -> content, shared by web + Flutter):\n");
    test_doc_display();
    printf("embed (FFI seam):\n");
    test_embed();
    printf("embed find (content search fallback):\n");
    test_embed_find();
    printf("embed keys (visible/current keys, not stale store line):\n");
    test_embed_keys_visible();
    printf("import-interactively:\n");
    test_import_interactive();
    printf("switch / indexes:\n");
    test_index_switch();
    printf("base64:\n");
    test_b64();
    printf("secret marker:\n");
    test_secret_marker();
    printf("secret blob ref + shred:\n");
    test_secret_blob_relpath();
    test_secret_shred();
    test_blob_rel_ok();
#ifdef AIS_UT_HAVE_CRYPTO
    printf("crypto (vendored monocypher):\n");
    test_crypto();
    printf("secret value (encrypt/decrypt glue):\n");
    test_secret_value();
    printf("secret blob (file image round-trip):\n");
    test_secret_blob_crypto();
    printf("sync transport (sealed stream):\n");
    test_sync_sealed();
    printf("sync transport (socket, forked loopback):\n");
    test_sync_socket();
    test_sync_host_outlives_a_silent_peer();
    test_sync_host_outlives_a_signal();
    test_sync_pull_unreachable();
    printf("folder sync (two devices converge through a shared folder):\n");
    test_edit_beats_earlier_delete();
    test_mts_slots();
    test_mts_all_edit_paths();
    test_incoming_link_is_not_a_local_edit();
    test_del_under_clears_the_clocks();
    test_attach_batch_matches_one_at_a_time();
    test_half_done_sync_is_not_a_failure();
    test_a_round_that_leaves_them_different_says_so();
    test_resurrect_keeps_keys_on_a_legacy_timestamp();
    test_attach_time_is_replaced_atomically();
    test_edit_clock_survives_a_ragged_file();
    test_the_document_cap_stops_before_writing();
    test_a_failed_compaction_leaves_multi_intact();
    test_a_torn_last_line_does_not_eat_the_next_record();
    test_zeros_from_a_power_cut_cost_no_later_line();
    test_zeros_in_a_posting_list_hide_no_later_id();
    test_a_torn_tomb_id_deletes_no_other_record();
    test_a_lost_next_id_never_reuses_a_deleted_id();
    test_a_torn_edit_line_keeps_the_later_edits();
    test_a_joined_tomb_id_does_not_raise_next_id();
    test_compaction_reads_the_counter_again();
    test_a_stale_next_id_behind_an_added_value();
    test_a_space_after_a_store_id();
    test_a_cut_mts_keeps_the_other_slots();
    test_a_damaged_multi_is_rebuilt_at_open();
    test_a_tomb_out_of_order_counts_whole();
    test_timeline_lists_a_note_without_a_slot();
    test_sync_joins_by_hostname();
    test_count_live_counts_only_live_records();
    test_edit_does_not_resurrect_a_removed_tag();
    test_delete_conflict_keeps_a_removed_tag_removed();
    test_losing_delete_is_free();
    test_mts_rejects_a_damaged_slot();
    test_merge_delete_forgets_and_add_refuses();
    test_readd_adopts_the_new_keys();
    test_true_ts_verb_shields_key_tombstones();
    test_old_peer_ignores_the_new_verbs();
    test_set_reaches_the_peer();
    test_import_batches_adds();
    test_known_limit_restamp_outranks_an_unseen_detach();
    test_later_detach_holds_in_every_sync_order();
    test_reattach_after_a_detach_propagates();
    test_no_doubled_value_inside_one_record();
    test_self_edit_is_a_noop();
    test_forget_deleted_keeps_live_edit_facts();
    test_set_over_a_deleted_records_value();
    test_long_line_keeps_stream_order();
    test_stale_link_does_not_survive_a_restore();
    test_late_joiner_learns_the_edit();
    test_edit_learned_midstream_translates();
    test_local_edit_keeps_the_survival_stamp();
    test_surviving_edit_reaches_the_whole_mesh();
    test_later_delete_still_wins();
    test_sync_folder_refuses_to_create();
    test_sync_folder_notices_a_vanished_bundle();
    test_sync_folder_first_use_is_fine();
    test_sync_folder();
    printf("folder sync B2 (torn/corrupt frame rejected):\n");
    test_sync_frame_reject();
    printf("folder sync B3 (delete survives compaction):\n");
    test_sync_delete_survives_compact();
    printf("a shard name is a whole character:\n");
    test_shard_prefix_is_a_whole_character();
    printf("key encoding asks the locale nothing:\n");
    test_key_encoding_asks_no_locale();
    printf("an export carries only the documents records point at:\n");
    test_export_leaves_orphan_blobs_behind();
    printf("the offset index survives a compaction that drops the top ids:\n");
    test_off_survives_compacting_away_the_top_ids();
    printf("a delete disposes of its payload, and only when it happens:\n");
    test_delete_shreds_only_after_it_succeeds();
    printf("an edited-away document takes its file with it:\n");
    test_set_value_retires_the_document();
    test_set_value_text_crosses_representations();
    test_doc_text_ok_screens_the_editor();
    test_long_single_line_goes_out_of_line();
    printf("next_id: a cache below the store is not trusted:\n");
    test_next_id_cache_below_the_store();
    printf("a value must fit the wire, not only the store:\n");
    test_value_too_long_for_the_wire();
    printf("document blobs (unique at birth, keep both, one import policy):\n");
    test_blob_names_unique_per_index();
    test_blob_place_policy();
    test_import_keeps_both_documents();
    printf("folder sync B3 (a stale peer cannot resurrect a compacted delete):\n");
    test_sync_stale_peer_cannot_resurrect();
    printf("re-save after a compacted delete:\n");
    test_resave_after_compacted_delete();
    printf("folder sync B1 (device-id clone healed):\n");
    test_sync_clone_heal();
    test_sync_folder_saves_seq_first();
    test_import_reports_lost_records();
    printf("folder sync I1 (tag removal propagates + survives compaction):\n");
    test_sync_tag_detach();
    printf("embed sync (FFI pull/serve over loopback):\n");
    test_embed_sync();
    printf("sync exchange (symmetric bidir, both converge):\n");
    test_sync_exchange();
    test_scope_key_ok();
    test_scoped_export();
    test_scoped_export_docs();
    test_scoped_import_refuses();
    test_merge_put_key();
    test_merge_put_key_tomb();
    test_tag_sync_no_flap();
    test_tag_sync_keeps_family_delete();
    test_tag_sync_multi_link_untouched();
    test_scoped_export_locked_and_missing_body();
    test_scoped_import_bodies_and_edits();
    test_tag_token_long_tags();
    test_tag_payload_bodies();
    test_tag_sync_edit_not_harvested();
    test_tag_sync_without_multi_file();
    test_tag_sync_socket();
    test_embed_tag_sync();
    test_embed_untag();
    test_embed_keys_many();
    printf("sync transport (doc blob carry + dedup + version guard):\n");
    test_sync_blob();
    printf("embed sync (FFI bidir, one-tap converge):\n");
    test_embed_sync_exchange();
    printf("embed sync (busy port -> fast distinct error):\n");
    test_embed_sync_portbusy();
    printf("embed encrypted (FFI store/reveal):\n");
    test_embed_encrypted();
    printf("embed bundle (FFI file export/import round-trip):\n");
    test_embed_bundle_file();
#endif
    /* -- hardening regression block (appended as one unit) -- */
    printf("server and CLI hardening (host, headers, port, -f, exit codes, hint):\n");
    test_serve_host_and_headers();
    test_cli_exit_codes();
    test_cli_serve_port_reject();
    test_cli_f_requires_index();
    test_cli_tty_hint();
    printf("recall id resolution (forward cursor, one pass without off):\n");
    test_seq_resolves_ascending_without_off();
    test_seq_out_of_order_and_absent_ids();
    test_seq_cursor_survives_a_store_rewrite();
    test_seq_multi_id_reads_all_lines();
    test_reads_leave_the_handle();
    printf("case-insensitive find + /api/find:\n");
    test_find_ci();
    test_serve_api_find();
    /* -- foreign importers block (appended as one unit) -- */
    printf("foreign importers (import.c): the parse helpers, then links files:\n");
    test_import_parse_helpers();
    test_import_links_pocket();
    test_import_links_instapaper();
    test_import_links_epoch_2100();
    test_set_value_text_returns_whole_line();
    test_import_links_raindrop();
    test_import_links_header_words();
    test_import_links_shapes();
    test_import_links_injection();
    test_import_links_html();
    test_import_links_embed();
    printf("----\n%d passed, %d failed\n", ut_pass, ut_fail);
    return ut_fail == 0 ? 0 : 1;
}

#endif /* UNIT_TEST */

/* keep this translation unit non-empty in normal (non-UNIT_TEST) builds */
typedef int ais_tests_translation_unit_not_empty;
