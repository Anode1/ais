/* sync.c -- LAN sync transport: seal an index's merge stream under a one-time token,
 * and apply a received sealed stream. See sync.h. The socket layer only moves the
 * sealed blob between two devices; the crypto + merge happen here.
 *
 * The crypto module is required; without it the functions compile to inert stubs
 * that return -1, leaving the rest of ais unaffected. Sockets are BSD on POSIX and
 * Winsock on native Windows, through the shims in win.h. */
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "feed.h"
#include "key.h"           /* key_encode: the tag a tag sync is keyed to */
#include "sync.h"
#include "log.h"           /* debug(): the -d trace */

/* Mark this index as having a sync peer, with a marker of its own: `syncid` is the
 * FOLDER protocol's device identity and is never written by a LAN round, so anything
 * keyed on it is blind to every LAN user. */
static void sync_mark_peered(ais *a)
{
    char path[AIS_PATH_MAX];
    FILE *f;
    if (snprintf(path, sizeof path, "%s/synced", a->dir) >= (int)sizeof path) return;
    f = fopen(path, "w");
    if (f != NULL) fclose(f);          /* presence is the whole signal */
}


#if defined(__has_include) && __has_include("crypto/monocypher.h")
#  define SYNC_HAVE 1
#  include "crypto/ais_crypto.h"
#  include "win.h"            /* Winsock, poll, fsync and temp-file shims on native Windows */
#  ifndef _WIN32
#    include <sys/socket.h>
#    include <netinet/in.h>
#    include <arpa/inet.h>
#    include <netdb.h>        /* getaddrinfo: join by hostname, not only a dotted quad */
#  endif
#  include <sys/stat.h>
#  include <sys/time.h>
#  include <dirent.h>
#  include <fcntl.h>
#  include <time.h>
#  include <unistd.h>
#  include <errno.h>
#  include <signal.h>
#  ifndef _WIN32
#    include <poll.h>
#  endif
#endif

/* Parse a sync URL into HOST and *PORT. Pure string logic (no sockets), so it is always
 * compiled and unit-testable. See sync.h. */
int sync_parse_url(const char *url, char *host, size_t hostsz, int *port)
{
    const char *p, *slash;
    char *colon;
    size_t plen;

    if (url == NULL || host == NULL || hostsz == 0 || port == NULL)
        return -1;
    *port = AIS_SYNC_PORT;
    p = url;
    if (strncmp(p, "http://", 7) == 0)       p += 7;
    else if (strncmp(p, "https://", 8) == 0) p += 8;
    slash = strchr(p, '/');
    plen = slash ? (size_t)(slash - p) : strlen(p);      /* host[:port], drop any path */
    if (plen >= hostsz) plen = hostsz - 1;
    memcpy(host, p, plen);
    host[plen] = '\0';
    colon = strrchr(host, ':');
    /* A port outside 1..65535 is a typo (the digits were read off another
     * screen), not a request for the default: say so, as --serve does. */
    if (colon) { *colon = '\0'; *port = atoi(colon + 1); if (*port <= 0 || *port > 65535) return -1; }
    return (host[0] == '\0') ? -1 : 0;
}

/* One strict decimal octet at *P (no leading zero, 0..255), or -1. Advances *P. */
static int url_octet(const char **p)
{
    const char *q = *p;
    int v = 0, n = 0;

    if (q[0] == '0' && q[1] >= '0' && q[1] <= '9')
        return -1;                       /* the resolver reads a leading zero as octal */
    while (*q >= '0' && *q <= '9' && n < 3) { v = v * 10 + (*q - '0'); q++; n++; }
    if (n == 0 || v > 255 || (*q >= '0' && *q <= '9'))
        return -1;
    *p = q;
    return v;
}

static int url_ends(const char *host, size_t hl, const char *suffix)
{
    size_t sl = strlen(suffix), i;

    if (hl <= sl)
        return 0;
    for (i = 0; i < sl; i++) {
        char c = host[hl - sl + i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != suffix[i])
            return 0;
    }
    return 1;
}

/* See sync.h. */
int sync_url_is_local(const char *url)
{
    char host[128];
    const char *p;
    int port, b[4], i;
    size_t hl;

    if (sync_parse_url(url, host, sizeof host, &port) != 0)
        return -1;
    p = host;
    for (i = 0; i < 4; i++) {
        b[i] = url_octet(&p);
        if (b[i] < 0 || *p != (i < 3 ? '.' : '\0'))
            break;
        p++;
    }
    if (i == 4)
        return b[0] == 10 || b[0] == 127
            || (b[0] == 192 && b[1] == 168)
            || (b[0] == 169 && b[1] == 254)
            || (b[0] == 172 && b[1] >= 16 && b[1] <= 31)
            || (b[0] == 100 && b[1] >= 64 && b[1] <= 127);
    hl = strlen(host);
    /* A name is letters, digits, '.', '-' and '_'. Anything else ("evil.com#.local",
     * "user@host") is a string the resolver and a URL parser may read differently. */
    for (p = host; *p != '\0'; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '.' || *p == '-' || *p == '_'))
            return 0;
    if (strchr(host, '.') == NULL)       /* one label: a DHCP name, /etc/hosts */
        return (host[0] >= 'a' && host[0] <= 'z') || (host[0] >= 'A' && host[0] <= 'Z');
    if (hl > 0 && host[hl - 1] == '.') {
        if (strchr(host, '.') == host + hl - 1)
            return 0;                    /* "ai.": rooted, so a top-level domain */
        hl--;                            /* a rooted name: "laptop.local." */
    }
    return url_ends(host, hl, ".local") || url_ends(host, hl, ".lan")
        || url_ends(host, hl, ".home.arpa");
}

#ifdef SYNC_HAVE

/* A FILE that collects what is written into a malloc'd buffer, and a FILE that
 * reads from a string: open_memstream and fmemopen on POSIX. MinGW has neither,
 * so there both are a temp file, read back on close or written before the first
 * read. Both ends of a sync hold the bundle in memory anyway (the wire cap is
 * AIS_SYNC_MAX_BLOB), so the detour changes nothing but the platform. */
#ifdef _WIN32
static FILE *bufstream_open(char **buf, size_t *len)
{
    *buf = NULL; *len = 0;
    return ais_tmpfile();
}
static int bufstream_close(FILE *f, char **buf, size_t *len)
{
    long n;
    if (fflush(f) != 0 || (n = ftell(f)) < 0) { fclose(f); return -1; }
    rewind(f);
    *buf = malloc((size_t)n + 1);
    if (*buf == NULL || fread(*buf, 1, (size_t)n, f) != (size_t)n) {
        free(*buf); *buf = NULL; fclose(f);
        return -1;
    }
    (*buf)[n] = '\0';
    *len = (size_t)n;
    fclose(f);
    return 0;
}
static FILE *strstream_open(const char *s, size_t n)
{
    FILE *f = ais_tmpfile();
    if (f == NULL) return NULL;
    if (fwrite(s, 1, n, f) != n || fflush(f) != 0) { fclose(f); return NULL; }
    rewind(f);
    return f;
}
#else
static FILE *bufstream_open(char **buf, size_t *len)
{
    *buf = NULL; *len = 0;
    return open_memstream(buf, len);
}
static int bufstream_close(FILE *f, char **buf, size_t *len)
{
    (void)buf; (void)len;                      /* the stream fills them on close */
    return fclose(f);
}
static FILE *strstream_open(const char *s, size_t n)
{
    return fmemopen((void *)s, n, "r");
}
#endif

/* Assemble the raw (UNSEALED) bundle: version byte + blob sections + merge stream,
 * the shared core both the file bundle (plaintext) and LAN sync (which seals this)
 * use. Allocates *OUT (caller frees). Enforces the same size cap as the wire. */
int sync_export_plain(ais *a, uint8_t **out, size_t *out_len)
{
    char *buf = NULL;
    size_t blen = 0;
    FILE *ms;
    uint8_t ver = AIS_SYNC_PROTO;

    if (!a || !out || !out_len)
        return -1;
    ms = bufstream_open(&buf, &blen);          /* capture version + blobs + merge stream */
    if (ms == NULL)
        return -1;
    if (fwrite(&ver, 1, 1, ms) != 1) { fclose(ms); free(buf); return -1; }
    /* feed_export emits the blob sections itself; do not add them here. CAPPED as it
     * streams: this buffer grows in memory, so the size check after fclose below can
     * only fire once the whole thing is already allocated -- fine for the record text,
     * hopeless for documents, where a large blobs/ is an OOM before it is a refusal.
     * A document past the cap is skipped and the call returns 0, so this branch
     * fires only if that contract changes. */
    if (feed_export_capped(a, ms, AIS_SYNC_MAX_BLOB) != 0) {
        fclose(ms);
        free(buf);
        return -1;
    }
    if (bufstream_close(ms, &buf, &blen) != 0) { free(buf); return -1; }
    if (blen > AIS_SYNC_MAX_BLOB) {            /* cap the plain side too (the import side matches) */
        fprintf(stderr, "sync: index too large (%zu bytes > %lu-byte cap)\n",
                blen, (unsigned long)AIS_SYNC_MAX_BLOB);
        free(buf);
        return -1;
    }
    *out = (uint8_t *)buf;
    *out_len = blen;
    return 0;
}

int sync_export_sealed(ais *a, const char *token, uint8_t **out, size_t *out_len)
{
    uint8_t *buf = NULL;
    size_t blen = 0;
    uint8_t kseal[32];
    int rc;

    if (!a || !token || !out || !out_len)
        return -1;
    if (sync_export_plain(a, &buf, &blen) != 0)
        return -1;

    /* seal under a SUBKEY of the token, not the token itself: the auth proof on the wire
     * never yields this key (domain-separated derivation). */
    aisc_subkey((const uint8_t *)token, strlen(token), "ais-sync-seal-v1", NULL, 0, kseal);
    rc = aisc_seal_key(kseal, buf, blen, out, out_len);
    aisc_wipe(kseal, sizeof kseal);
    if (blen)
        aisc_wipe(buf, blen);                  /* the cleartext export held secrets */
    free(buf);
    return (rc == AISC_OK) ? 0 : -1;
}

/* Write DATA[0..dlen) to a temp under blobs/ and hand it to doc.c, which owns
 * the keep-both policy for every arriving document (see ais_doc_blob_place). The
 * private copy that used to live here disagreed with feed.c's, and its renames
 * chained: a value rewritten X -> X-1 could be rewritten again by a later pair
 * into X-1-1, leaving a record pointing at a body it was never exported with. */
static int place_blob(const char *dir, const char *relpath,
                      const uint8_t *data, size_t dlen, char *outrel, size_t outsz)
{
    char blobsdir[AIS_PATH_MAX], tmp[AIS_PATH_MAX];
    FILE *f;

    if (snprintf(blobsdir, sizeof blobsdir, "%s/blobs", dir) >= (int)sizeof blobsdir)
        return -1;
    if (mkdir(blobsdir, 0777) != 0 && errno != EEXIST)
        return -1;
    if (snprintf(tmp, sizeof tmp, "%s/.incoming-%ld.tmp", blobsdir, AIS_WRITER_TAG())
            >= (int)sizeof tmp)
        return -1;
    f = fopen(tmp, "wb");
    if (f == NULL)
        return -1;
    if ((dlen > 0 && fwrite(data, 1, dlen, f) != dlen) || fclose(f) != 0) {
        unlink(tmp);
        return -1;
    }
    /* RELPATH is the peer's, so it is attacker data; ais_doc_blob_place refuses
     * anything ais_blob_rel_ok rejects, and TMP is named here, not by the peer. */
    if (ais_doc_blob_place(dir, relpath, tmp, outrel, outsz) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static int import_one_blob(const char *dir, const char *relpath,
                           const uint8_t *data, size_t dlen, ais_blobmap *m)
{
    char outrel[AIS_PATH_MAX];

    if (place_blob(dir, relpath, data, dlen, outrel, sizeof outrel) != 0)
        return -1;
    if (strcmp(outrel, relpath) != 0)
        return ais_blobmap_add(m, relpath, outrel);
    return 0;
}

/* Parse + merge a raw (UNSEALED) bundle DATA[0..len): version gate, blob-import loop,
 * then feed the record text into the merge. Shared by the file bundle (plaintext) and
 * LAN sync (which unseals into this). DATA is owned by the caller (not freed/wiped
 * here). Returns 0, -1 (bad args / malformed / I/O), or -2 (unrecognized version
 * byte -- a LOUD failure, never a silent mis-parse). */
int sync_import_plain(ais *a, const uint8_t *data, size_t len)
{
    int ret = -1;
    FILE *mf;
    ais_blobmap map = { NULL, NULL, 0, 0 };
    size_t off;
    char *rectext = NULL;

    if (!a || !data)
        return -1;

    /* Which container is this? The app's bundle is a version byte followed by
     * exactly the bytes `ais --export` writes, so a bare merge stream without that
     * byte is sniffed and accepted too. The framed device bundle is refused: it has
     * a binary header, so reading it as records would invent them. The whole
     * 0x00-0x1F range stays reserved for future container versions, which fail
     * LOUDLY rather than being taken for text. */
    if (len < 1)
        return -2;
    if (len >= 4 && memcmp(data, "AISB", 4) == 0)
        return -2;                              /* a folder-sync bundle, not an interchange file */
    if (data[0] == AIS_SYNC_PROTO)
        off = 1;                                /* past the version byte */
    else if (data[0] < 0x20)
        return -2;                              /* a container version we do not know */
    else
        off = 0;                                /* a bare merge stream, or a --dump */

    /* Blob section: each "B|relpath|size\n" header is followed by <size> raw
     * bytes. The first line that does not start with "B|" ends the section and
     * begins the record text (which runs to the end of the payload). */
    while (off < len) {
        const uint8_t *line = data + off;
        const uint8_t *nl;
        size_t linelen;
        char relpath[AIS_PATH_MAX];
        long size;
        const char *bar1, *bar2;
        char hdr[AIS_PATH_MAX + 32];

        if (!(len - off >= 2 && line[0] == 'B' && line[1] == '|'))
            break;                              /* not a blob header: records begin here */
        nl = memchr(line, '\n', len - off);
        if (nl == NULL) goto done;              /* truncated header */
        linelen = (size_t)(nl - line);
        if (linelen >= sizeof hdr) goto done;
        memcpy(hdr, line, linelen);
        hdr[linelen] = '\0';
        bar1 = strchr(hdr + 2, '|');            /* hdr is "B|relpath|size" */
        if (bar1 == NULL) goto done;
        bar2 = strchr(bar1 + 1, '|');
        if (bar2 != NULL) goto done;            /* a '|' in relpath: malformed */
        if ((size_t)(bar1 - (hdr + 2)) >= sizeof relpath) goto done;
        memcpy(relpath, hdr + 2, (size_t)(bar1 - (hdr + 2)));
        relpath[bar1 - (hdr + 2)] = '\0';
        size = atol(bar1 + 1);
        if (size < 0) goto done;
        off += linelen + 1;                     /* consume the header + its '\n' */
        if ((size_t)size > len - off) goto done;  /* content runs past the buffer */
        if (import_one_blob(a->dir, relpath, data + off, (size_t)size, &map) != 0)
            goto done;
        off += (size_t)size;                    /* past the raw content */
    }

    /* Record text = the rest of the payload, NUL-terminated for the string stream. */
    rectext = malloc(len - off + 1);
    if (rectext == NULL) goto done;
    memcpy(rectext, data + off, len - off);
    rectext[len - off] = '\0';

    mf = strstream_open(rectext, strlen(rectext));
    if (mf == NULL) goto done;
    if (feed_import_from_map(a, mf, &map) == 0)  /* record stream -> merge, values
                                                  * repointed once each */
        ret = 0;
    fclose(mf);

done:
    ais_blobmap_free(&map);
    if (rectext) free(rectext);
    return ret;
}

int sync_import_sealed(ais *a, const char *token, const uint8_t *sealed, size_t len)
{
    uint8_t *plain = NULL;
    size_t plen = 0;
    uint8_t kseal[32];
    int rc, ret;

    if (!a || !token || !sealed)
        return -1;
    /* authenticate FIRST: a wrong token or any tampering fails here, before any merge */
    aisc_subkey((const uint8_t *)token, strlen(token), "ais-sync-seal-v1", NULL, 0, kseal);
    rc = aisc_unseal_key(kseal, sealed, len, &plain, &plen);
    aisc_wipe(kseal, sizeof kseal);
    if (rc != AISC_OK)
        return -1;

    ret = sync_import_plain(a, plain, plen);    /* version gate + blob loop + merge */

    aisc_wipe(plain, plen);                      /* the unsealed cleartext held secrets */
    free(plain);
    return ret;
}

/* ----- a tag sync's payload (SYNC_PROTOCOL.md, "Tag sync") -----
 * The same container as the whole-index bundle: the version byte, the B|
 * bodies, the record lines. What differs is what goes in (feed_export_scoped)
 * and what is taken out (feed_import_scoped), and the key it is sealed under. */

int sync_tag_token(const char *token, const char *tag, char *out, size_t outsz)
{
    static const char hex[] = "0123456789abcdef";
    char enc[AIS_KEY_MAX];
    uint8_t k[32];
    int i;

    if (token == NULL || out == NULL || outsz < 65 || !ais_scope_key_ok(tag) ||
        key_encode(tag, enc, sizeof enc) != 0)
        return -1;
    /* The tag goes in 64 bytes at a time, each piece keyed by the result of the
     * one before, then its length: aisc_subkey reads at most 128 bytes of label
     * and context, and in one call two long tags with a common beginning
     * derived the same token. */
    {
        size_t el = strlen(enc), off = 0;
        uint8_t lenb[2];

        aisc_subkey((const uint8_t *)token, strlen(token), "ais-sync-tag-v1", NULL, 0, k);
        while (off < el) {
            size_t n = (el - off > 64) ? 64 : el - off;
            aisc_subkey(k, sizeof k, "ais-sync-tag-part", (const uint8_t *)enc + off, n, k);
            off += n;
        }
        lenb[0] = (uint8_t)(el >> 8);
        lenb[1] = (uint8_t)el;
        aisc_subkey(k, sizeof k, "ais-sync-tag-len", lenb, sizeof lenb, k);
    }
    for (i = 0; i < 32; i++) {
        out[2 * i]     = hex[k[i] >> 4];
        out[2 * i + 1] = hex[k[i] & 15];
    }
    out[64] = '\0';
    aisc_wipe(k, sizeof k);
    return 0;
}

int sync_tag_count(ais *a, const char *tag, long *records, long *locked)
{
    return (a == NULL) ? -1 : feed_export_scoped(a, NULL, 0, tag, records, locked);
}

static int export_plain_tag(ais *a, const char *tag, uint8_t **out, size_t *out_len,
                            long *records)
{
    char *buf = NULL;
    size_t blen = 0;
    FILE *ms;
    uint8_t ver = AIS_SYNC_PROTO;

    ms = bufstream_open(&buf, &blen);
    if (ms == NULL)
        return -1;
    if (fwrite(&ver, 1, 1, ms) != 1 ||
        feed_export_scoped(a, ms, AIS_SYNC_MAX_BLOB, tag, records, NULL) != 0) {
        fclose(ms);
        free(buf);
        return -1;
    }
    if (bufstream_close(ms, &buf, &blen) != 0) { free(buf); return -1; }
    if (blen > AIS_SYNC_MAX_BLOB) {
        fprintf(stderr, "sync: the tag is too large (%zu bytes > %lu-byte cap)\n",
                blen, (unsigned long)AIS_SYNC_MAX_BLOB);
        free(buf);
        return -1;
    }
    *out = (uint8_t *)buf;
    *out_len = blen;
    return 0;
}

/* The bodies a tag payload carried, located and NOT yet written. One is placed
 * when a line the import reads points at it, and removed again if no live
 * record holds that value once the line is merged (feed_import_scoped), so a
 * peer cannot leave files here that nothing refers to. At most
 * AIS_TAG_MAX_BODIES of them: each costs a struct and a linear lookup, and a
 * payload of ten million empty ones took half a gigabyte and hours. */
#define AIS_TAG_MAX_BODIES 4096
#define AIS_TAG_MAX_WRONG  16      /* wrong proofs a tag host takes before it stops */
/* Seconds a connection has to answer the challenge. One that says nothing (a port
 * scan, a browser's spare connection) holds the host that long, with the device that
 * has the code waiting behind it for the 10 s the app gives a read. */
#define AIS_SYNC_HELLO_S 3
struct tagblob { const char *rel; size_t rellen; const uint8_t *data; size_t size;
                 char *placed; int made; };   /* made: this call created the file */
struct tagblobs { const char *dir; struct tagblob *b; int n, cap; };

static int tagblob_take(void *ctx, const char *rel, char *outrel, size_t outsz)
{
    struct tagblobs *T = ctx;
    size_t rl = strlen(rel);
    int i;

    if (outrel == NULL) {                       /* REL here is a PLACED name: not wanted */
        for (i = 0; i < T->n; i++) {
            struct tagblob *b = &T->b[i];
            char path[AIS_PATH_MAX];
            if (b->placed == NULL || strcmp(b->placed, rel) != 0)
                continue;
            /* Only a file this payload CREATED. Identical bytes under a name
             * already here are "placed" as that existing file, which may be the
             * body of a locked document or of a record this sync never saw. */
            if (b->made &&
                snprintf(path, sizeof path, "%s/%s", T->dir, b->placed) < (int)sizeof path)
                unlink(path);
            free(b->placed);
            b->placed = NULL;
        }
        return 0;
    }
    for (i = 0; i < T->n; i++) {
        struct tagblob *b = &T->b[i];
        if (b->rellen != rl || memcmp(b->rel, rel, rl) != 0)
            continue;
        if (b->placed == NULL) {
            char now[AIS_PATH_MAX], want[AIS_PATH_MAX];
            struct stat st;
            int was = (snprintf(want, sizeof want, "%s/%s", T->dir, rel) < (int)sizeof want)
                      && lstat(want, &st) == 0;
            if (place_blob(T->dir, rel, b->data, b->size, now, sizeof now) != 0)
                return -1;
            b->made = !(was && strcmp(now, rel) == 0);
            b->placed = strdup(now);
            if (b->placed == NULL)
                return -1;
        }
        return (snprintf(outrel, outsz, "%s", b->placed) < (int)outsz) ? 0 : -1;
    }
    return -1;                                  /* the payload held no such body */
}

static int import_plain_tag(ais *a, const char *tag, const uint8_t *data, size_t len,
                            long *created, long *tagged)
{
    struct tagblobs T = { NULL, NULL, 0, 0 };
    size_t off = 1;
    char *rectext = NULL;
    FILE *mf;
    int ret = -1, i;

    if (len < 1 || data[0] != AIS_SYNC_PROTO)
        return -2;
    T.dir = a->dir;
    while (off < len) {                         /* the B| section, as sync_import_plain reads it */
        const uint8_t *line = data + off, *nl, *bar;
        size_t linelen;
        long size;
        char num[24];

        if (!(len - off >= 2 && line[0] == 'B' && line[1] == '|'))
            break;
        nl = memchr(line, '\n', len - off);
        if (nl == NULL) goto done;
        linelen = (size_t)(nl - line);
        bar = memchr(line + 2, '|', linelen - 2);
        if (bar == NULL || memchr(bar + 1, '|', (size_t)(nl - bar - 1)) != NULL) goto done;
        if ((size_t)(nl - bar - 1) >= sizeof num || (size_t)(bar - (line + 2)) >= AIS_PATH_MAX)
            goto done;
        memcpy(num, bar + 1, (size_t)(nl - bar - 1));
        num[nl - bar - 1] = '\0';
        size = atol(num);
        if (size < 0) goto done;
        off += linelen + 1;
        if ((size_t)size > len - off) goto done;
        if (T.n == AIS_TAG_MAX_BODIES) goto done;   /* refused whole */
        if (T.n == T.cap) {
            int cap = T.cap ? T.cap * 2 : 16;
            void *p = realloc(T.b, (size_t)cap * sizeof *T.b);
            if (p == NULL) goto done;
            T.b = p;
            T.cap = cap;
        }
        T.b[T.n].rel = (const char *)line + 2;
        T.b[T.n].rellen = (size_t)(bar - (line + 2));
        T.b[T.n].data = data + off;
        T.b[T.n].size = (size_t)size;
        T.b[T.n].placed = NULL;
        T.b[T.n].made = 0;
        T.n++;
        off += (size_t)size;
    }
    rectext = malloc(len - off + 1);
    if (rectext == NULL) goto done;
    memcpy(rectext, data + off, len - off);
    rectext[len - off] = '\0';
    mf = strstream_open(rectext, strlen(rectext));
    if (mf == NULL) goto done;
    ret = feed_import_scoped(a, mf, tag, tagblob_take, &T, created, tagged);
    fclose(mf);

done:
    for (i = 0; i < T.n; i++)
        free(T.b[i].placed);
    free(T.b);
    free(rectext);
    return ret;
}

/* Seal and unseal for either scope: TAG NULL is the whole index. In a tag sync
 * TOKEN is already the derived one (sync_tag_token). */
/* The unsealed tag payload, for a caller with its own transport and for the
 * tests: see sync.h. */
int sync_export_plain_tag(ais *a, const char *tag, uint8_t **out, size_t *out_len, long *records)
{
    if (a == NULL || out == NULL || out_len == NULL || !ais_scope_key_ok(tag))
        return -1;
    return export_plain_tag(a, tag, out, out_len, records);
}

int sync_import_plain_tag(ais *a, const char *tag, const uint8_t *data, size_t len,
                          long *created, long *tagged)
{
    if (a == NULL || data == NULL || !ais_scope_key_ok(tag))
        return -1;
    return import_plain_tag(a, tag, data, len, created, tagged);
}

static int export_sealed_x(ais *a, const char *token, const char *tag,
                           uint8_t **out, size_t *out_len, long *records)
{
    uint8_t *buf = NULL;
    size_t blen = 0;
    uint8_t kseal[32];
    int rc;

    if (tag == NULL)
        return sync_export_sealed(a, token, out, out_len);
    if (export_plain_tag(a, tag, &buf, &blen, records) != 0)
        return -1;
    aisc_subkey((const uint8_t *)token, strlen(token), "ais-sync-seal-v1", NULL, 0, kseal);
    rc = aisc_seal_key(kseal, buf, blen, out, out_len);
    aisc_wipe(kseal, sizeof kseal);
    if (blen)
        aisc_wipe(buf, blen);
    free(buf);
    return (rc == AISC_OK) ? 0 : -1;
}

static int import_sealed_x(ais *a, const char *token, const char *tag,
                           const uint8_t *sealed, size_t len, long *created, long *tagged)
{
    uint8_t *plain = NULL;
    size_t plen = 0;
    uint8_t kseal[32];
    int rc, ret;

    if (tag == NULL)
        return sync_import_sealed(a, token, sealed, len);
    aisc_subkey((const uint8_t *)token, strlen(token), "ais-sync-seal-v1", NULL, 0, kseal);
    rc = aisc_unseal_key(kseal, sealed, len, &plain, &plen);
    aisc_wipe(kseal, sizeof kseal);
    if (rc != AISC_OK)
        return -1;
    ret = import_plain_tag(a, tag, plain, plen, created, tagged);
    aisc_wipe(plain, plen);
    free(plain);
    return ret;
}

/* ----- the socket layer: move the sealed blob between two devices on the LAN ----- */

static int write_all(int fd, const void *buf, size_t n) {
    const char *p = (const char *)buf;
    while (n > 0) {
        ssize_t w = SOCK_WRITE(fd, p, n);
        if (w < 0) { if (SOCK_INTR()) continue; return -1; }
        if (w == 0) return -1;
        p += w; n -= (size_t)w;
    }
    return 0;
}

static int read_all(int fd, void *buf, size_t n) {
    char *p = (char *)buf;
    while (n > 0) {
        ssize_t r = SOCK_READ(fd, p, n);
        if (r < 0) { if (SOCK_INTR()) continue; return -1; }
        if (r == 0) return -1;                  /* EOF before n bytes */
        p += r; n -= (size_t)r;
    }
    return 0;
}

/* Bound how long a stalled peer can hold us, so the transport never hangs. */
static void set_timeout(int fd, int secs) {
#ifdef _WIN32
    DWORD ms = (DWORD)secs * 1000;             /* Winsock takes milliseconds, not a timeval */
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&ms, sizeof ms);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char *)&ms, sizeof ms);
#else
    struct timeval tv;
    tv.tv_sec = secs;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
#endif
}

/* Winsock must be started before the first socket call; a no-op on POSIX. */
static void net_init(void) {
#ifdef _WIN32
    ais_net_init();
#endif
}

static int set_blocking(int fd, int blocking) {
#ifdef _WIN32
    u_long nb = blocking ? 0 : 1;
    return ioctlsocket((SOCKET)fd, FIONBIO, &nb) == 0 ? 0 : -1;
#else
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return -1;
    fl = blocking ? (fl & ~O_NONBLOCK) : (fl | O_NONBLOCK);
    return fcntl(fd, F_SETFL, fl) == 0 ? 0 : -1;
#endif
}

/* connect() bounded by MS. A host that drops the SYN (off the network, behind
 * a firewall, on another subnet) otherwise holds a blocking connect for the
 * kernel's own retry schedule, about two minutes on Linux and Android, and a
 * Join on a phone spun for that long before reporting anything. The socket is
 * blocking again on return, so the rest of the transport is unchanged. */
static int connect_bounded(int fd, const struct sockaddr *sa, socklen_t len, int ms) {
#ifndef _WIN32
    struct pollfd pfd;
#endif
    int err = 0;
    socklen_t elen = sizeof err;

    if (set_blocking(fd, 0) != 0) return -1;
    if (connect(fd, sa, len) == 0) return set_blocking(fd, 1);
#ifdef _WIN32
    if (WSAGetLastError() != WSAEWOULDBLOCK) return -1;
#else
    if (errno != EINPROGRESS) return -1;
#endif
#ifdef _WIN32
    /* select, not WSAPoll: before Windows 10 2004 WSAPoll reports nothing for a
     * refused non-blocking connect, and the attempt would wait out MS instead
     * of retrying in 100 ms. Winsock's select has always flagged it in exceptfds. */
    {
        fd_set wr, ex;
        struct timeval tv;
        FD_ZERO(&wr); FD_ZERO(&ex);
        FD_SET((SOCKET)fd, &wr); FD_SET((SOCKET)fd, &ex);
        tv.tv_sec = ms / 1000; tv.tv_usec = (ms % 1000) * 1000;
        if (select(0, NULL, &wr, &ex, &tv) <= 0) return -1;     /* nobody answered in time */
        if (FD_ISSET((SOCKET)fd, &ex)) return -1;               /* refused, unreachable */
    }
#else
    pfd.fd = fd; pfd.events = POLLOUT; pfd.revents = 0;
    if (poll(&pfd, 1, ms) <= 0) return -1;          /* nobody answered in time */
#endif
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *)&err, &elen) != 0 || err != 0)
        return -1;                                  /* refused, unreachable, reset */
    return set_blocking(fd, 1);
}

/* The host side for either scope. TAG NULL is the whole index; otherwise TOKEN
 * is the derived one, only the tag's records go out and only they are taken in. */
static int serve_core(ais *a, int port, const char *token, int timeout_s, int bidir,
                      const char *tag, sync_tag_stats *st) {
    int srv, cli = -1, rc = -1, one = 1;
    long survivals0;
    struct sockaddr_in addr;
    size_t tlen = strlen(token);
    uint8_t challenge[24], proof_want[32], proof_got[32];
    uint8_t *blob = NULL;
    size_t blen = 0;
    unsigned char lenbuf[4];

    net_init();
    srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) return -1;
    setsockopt(srv, SOL_SOCKET, AIS_SO_REUSE, (const char *)&one, sizeof one);
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);   /* LAN, not 127.0.0.1 -- a peer must reach it */
    addr.sin_port = htons((unsigned short)port);
    if (bind(srv, (struct sockaddr *)&addr, sizeof addr) != 0) { SOCK_CLOSE(srv); return -2; }   /* port busy */
    if (listen(srv, 1) != 0) { SOCK_CLOSE(srv); return -1; }

    survivals0 = a->survivals;               /* see AIS_SYNC_AGAIN in sync.h */

    /* Wait for a peer that proves the token, until the deadline. A mistyped
     * token used to end the session: the host exited, and the person had to
     * restart it and read off a NEW token, punishing the typo rather than
     * letting it be retyped. Only the HANDSHAKE repeats -- once our stream is on
     * the wire the exchange is single-shot as documented, because state has
     * moved. Retrying costs no secrecy: the token is 128 random bits, not a
     * guessable secret whose safety rests on one attempt. */
    {
        time_t deadline = time(NULL) + (timeout_s > 0 ? timeout_s : 0);
        int warned = 0, wrong = 0;

        for (;;) {
            struct pollfd pfd;
            int left_ms = -1;                   /* timeout_s <= 0: wait forever */
            int ready;

            if (timeout_s > 0) {
                double left = difftime(deadline, time(NULL));
                if (left <= 0) { SOCK_CLOSE(srv); return -1; }   /* nobody completed in time */
                left_ms = (int)(left * 1000);
            }
            pfd.fd = srv; pfd.events = POLLIN; pfd.revents = 0;
            /* Portable accept timeout: SO_RCVTIMEO does NOT bound accept() on
             * BSD/macOS, so wait for an incoming connection with poll() first. */
            ready = poll(&pfd, 1, left_ms);
            cli = (ready > 0) ? accept(srv, NULL, NULL) : -1;
            if (cli < 0) {
                if (ready != 0 && SOCK_INTR()) continue;   /* a signal, not the timeout */
                SOCK_CLOSE(srv);
                return -1;
            }
            set_timeout(cli, AIS_SYNC_HELLO_S);

            /* Challenge-response: prove the peer knows the token WITHOUT it crossing the wire.
             * Send a fresh random challenge; the peer must return the keyed proof of
             * (token, challenge). */
            if (aisc_random(challenge, sizeof challenge) != AISC_OK) goto done;
            if (write_all(cli, challenge, sizeof challenge) == 0
                && read_all(cli, proof_got, sizeof proof_got) == 0) {
                aisc_subkey((const uint8_t *)token, tlen, "ais-sync-auth-v1",
                            challenge, sizeof challenge, proof_want);
                if (aisc_verify(proof_got, proof_want)) {
                    set_timeout(cli, timeout_s);
                    break;                      /* authenticated: serve this peer */
                }
                if (!warned) {                  /* once, however many attempts follow */
                    fprintf(stderr, "sync: a device answered with the wrong token%s; still waiting.\n",
                            tag ? " or tag" : "");
                    warned = 1;
                }
                /* A tag sync ends after AIS_TAG_MAX_WRONG. The retry above is
                 * free for the whole index, whose only secret is 128 random
                 * bits. Here the tag is a second one, a word, and a wrong proof
                 * may be a guess at it by someone who holds the token. It may
                 * also be any device on the network sending 32 bytes, which is
                 * why the limit is not three: sixteen stops a dictionary and
                 * still costs a prankster sixteen connections to spend a code. */
                if (tag != NULL && ++wrong >= AIS_TAG_MAX_WRONG) {
                    fprintf(stderr, "sync: %d wrong answers; this code is spent.\n",
                            AIS_TAG_MAX_WRONG);
                    goto done;
                }
            }
            SOCK_CLOSE(cli);                    /* wrong token or a dropped connection */
            cli = -1;
        }
    }

    if (export_sealed_x(a, token, tag, &blob, &blen, st ? &st->sent : NULL) != 0) goto done;
    lenbuf[0] = (unsigned char)(blen >> 24);
    lenbuf[1] = (unsigned char)(blen >> 16);
    lenbuf[2] = (unsigned char)(blen >> 8);
    lenbuf[3] = (unsigned char)(blen);
    if (write_all(cli, lenbuf, 4) == 0 && write_all(cli, blob, blen) == 0) {
        if (!bidir) {
            rc = 0;
        } else {
            /* symmetric exchange: also receive and merge the peer's sealed stream,
             * which the seal (under the same token) authenticates -- so both sides
             * converge in one connection, with no sender/receiver role. */
            unsigned char rlen[4];
            uint8_t *rblob = NULL;
            size_t rblen = 0;
            /* Our stream is already on the wire and the peer merges it, so from
             * here on the exchange is at least HALF done. */
            rc = AIS_SYNC_PARTIAL;
            if (read_all(cli, rlen, 4) == 0) {
                rblen = ((size_t)rlen[0] << 24) | ((size_t)rlen[1] << 16)
                      | ((size_t)rlen[2] << 8) | (size_t)rlen[3];
                if (rblen > 0 && rblen <= AIS_SYNC_MAX_BLOB) {
                    rblob = malloc(rblen);
                    if (rblob && read_all(cli, rblob, rblen) == 0
                        && import_sealed_x(a, token, tag, rblob, rblen,
                                           st ? &st->arrived : NULL,
                                           st ? &st->tagged : NULL) == 0)
                        rc = 0;
                }
            }
            if (rblob) { aisc_wipe(rblob, rblen); free(rblob); }
        }
    }

done:
    aisc_wipe(challenge, sizeof challenge);
    aisc_wipe(proof_want, sizeof proof_want);
    aisc_wipe(proof_got, sizeof proof_got);
    if (blob) { aisc_wipe(blob, blen); free(blob); }
    if (cli >= 0) SOCK_CLOSE(cli);
    SOCK_CLOSE(srv);
    /* Our stream went out BEFORE we read theirs, so a survival decided while
     * merging it cannot have reached them. They still hold the delete. */
    if (rc == 0 && a->survivals != survivals0)
        rc = AIS_SYNC_AGAIN;
    return rc;
}

int sync_serve(ais *a, int port, const char *token, int timeout_s, int bidir) {
    return serve_core(a, port, token, timeout_s, bidir, NULL, NULL);
}

int sync_serve_tag(ais *a, int port, const char *token, const char *tag, int timeout_s,
                   sync_tag_stats *st) {
    char tt[65];
    int rc;

    if (st != NULL) st->sent = st->arrived = st->tagged = 0;
    if (a == NULL || sync_tag_token(token, tag, tt, sizeof tt) != 0)
        return -1;
    rc = serve_core(a, port, tt, timeout_s, 1, tag, st);
    aisc_wipe(tt, sizeof tt);
    return rc;
}

static int pull_core(ais *a, const char *host, int port, const char *token, int timeout_s,
                     int bidir, const char *tag, sync_tag_stats *st) {
    int fd, rc = -1, attempt;
    uint8_t *mine = NULL;
    size_t mlen = 0;
    struct sockaddr_in addr;
    unsigned char lenbuf[4];
    uint8_t challenge[24], proof[32];
    size_t blen;
    uint8_t *blob = NULL;

    net_init();
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        /* Not a dotted quad, so resolve it: "mylaptop.local" from mDNS, a router's
         * DHCP name and an /etc/hosts entry are the names people have for their own
         * machines. Costs nothing on the literal path, which inet_pton has taken. */
        struct addrinfo hints, *res = NULL;
        char portstr[16];
        int gai;

        memset(&hints, 0, sizeof hints);
        hints.ai_family = AF_INET;               /* the wire is IPv4 (see sync.h) */
        hints.ai_socktype = SOCK_STREAM;
        snprintf(portstr, sizeof portstr, "%d", port);
        gai = getaddrinfo(host, portstr, &hints, &res);
        if (gai != 0 || res == NULL)
            return -1;
        addr.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }

    /* Recreate the socket each attempt: after a failed connect(), BSD/macOS will not
     * let you connect() the same fd again (only Linux retries an unconnected fd
     * cleanly). The attempts share ONE deadline, TIMEOUT_S from now: a refusal
     * retries quickly (the server may still be binding), a silent host eats the
     * whole budget once and the call returns. */
    fd = -1;
    {
    time_t deadline = time(NULL) + (timeout_s > 0 ? timeout_s : 10);
    for (attempt = 0; attempt < 50; attempt++) {
        int left_ms = (int)(difftime(deadline, time(NULL)) * 1000);
        if (left_ms <= 0) return -1;                    /* out of time */
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        set_timeout(fd, timeout_s);
        if (connect_bounded(fd, (struct sockaddr *)&addr, sizeof addr, left_ms) == 0) break;
        SOCK_CLOSE(fd); fd = -1;
#ifdef _WIN32
        Sleep(100);
#else
        { struct timespec ts = { 0, 100000000L }; nanosleep(&ts, NULL); }   /* 100ms */
#endif
    }
    }
    if (fd < 0) return -1;                              /* never connected */

    /* answer the server's challenge with the keyed proof; the token never goes on the wire */
    if (read_all(fd, challenge, sizeof challenge) != 0) goto done;
    aisc_subkey((const uint8_t *)token, strlen(token), "ais-sync-auth-v1",
                challenge, sizeof challenge, proof);
    if (write_all(fd, proof, sizeof proof) != 0) goto done;

    if (read_all(fd, lenbuf, 4) != 0) goto done;
    blen = ((size_t)lenbuf[0] << 24) | ((size_t)lenbuf[1] << 16)
         | ((size_t)lenbuf[2] << 8) | (size_t)lenbuf[3];
    if (blen == 0 || blen > AIS_SYNC_MAX_BLOB) goto done;   /* match the seal-side cap */
    blob = malloc(blen);
    if (!blob) goto done;
    if (read_all(fd, blob, blen) != 0) goto done;

    /* A tag sync builds what it sends BEFORE it merges: the count the user
     * agreed to stays true, and a host cannot file a value it guessed under
     * the tag here and have this device send that record back. */
    if (tag != NULL && bidir &&
        export_sealed_x(a, token, tag, &mine, &mlen, st ? &st->sent : NULL) != 0)
        goto done;

    rc = import_sealed_x(a, token, tag, blob, blen,
                         st ? &st->arrived : NULL, st ? &st->tagged : NULL);

    if (rc == 0 && bidir) {
        /* symmetric exchange: seal and send our own stream back so the peer
         * converges too. Our index now includes what we just merged; the peer
         * re-merges idempotently. The local merge above has ALREADY succeeded, so
         * a failure from here is partial, not total: this device has the peer's
         * records and keeps them. */
        rc = AIS_SYNC_PARTIAL;
        if ((mine != NULL || sync_export_sealed(a, token, &mine, &mlen) == 0) && mlen > 0) {
            unsigned char slen[4];
            slen[0] = (unsigned char)(mlen >> 24);
            slen[1] = (unsigned char)(mlen >> 16);
            slen[2] = (unsigned char)(mlen >> 8);
            slen[3] = (unsigned char)(mlen);
            if (write_all(fd, slen, 4) == 0 && write_all(fd, mine, mlen) == 0)
                rc = 0;
        }
    }

done:
    aisc_wipe(challenge, sizeof challenge);
    aisc_wipe(proof, sizeof proof);
    if (mine) { aisc_wipe(mine, mlen); free(mine); }
    if (blob) free(blob);
    SOCK_CLOSE(fd);
    return rc;
}

int sync_pull(ais *a, const char *host, int port, const char *token, int timeout_s, int bidir) {
    return pull_core(a, host, port, token, timeout_s, bidir, NULL, NULL);
}

int sync_pull_tag(ais *a, const char *host, int port, const char *token, const char *tag,
                  int timeout_s, sync_tag_stats *st) {
    char tt[65];
    int rc;

    if (st != NULL) st->sent = st->arrived = st->tagged = 0;
    if (a == NULL || host == NULL || sync_tag_token(token, tag, tt, sizeof tt) != 0)
        return -1;
    rc = pull_core(a, host, port, tt, timeout_s, 1, tag, st);
    aisc_wipe(tt, sizeof tt);
    return rc;
}

/* ----- high-level CLI wrappers (token + pairing print + URL parse) ----- */

/* The primary LAN IP, via the connect-a-UDP-socket trick (no packet is sent). */
static int sync_local_ip(char *buf, size_t n) {
    int fd;
    struct sockaddr_in to, me;
    socklen_t ml = sizeof me;

    net_init();
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_port = htons(53);
    inet_pton(AF_INET, "8.8.8.8", &to.sin_addr);
    if (connect(fd, (struct sockaddr *)&to, sizeof to) != 0) { SOCK_CLOSE(fd); return -1; }
    if (getsockname(fd, (struct sockaddr *)&me, &ml) != 0) { SOCK_CLOSE(fd); return -1; }
    SOCK_CLOSE(fd);
    return (inet_ntop(AF_INET, &me.sin_addr, buf, n) == NULL) ? -1 : 0;
}

/* 1 when PORT can be bound now. A probe socket, bound and closed unconnected,
 * leaves no TIME_WAIT behind, so the listener that follows binds the same port. */
static int port_free(int port) {
    struct sockaddr_in addr;
    int s, ok, one = 1;

    net_init();
    s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return 0;
    /* The listener's own option. Without it this probe is stricter than the
     * bind it stands in for: a connection the last host closed (a mistyped
     * token is closed from the host's end) lingers in TIME_WAIT, and hosting
     * again within the minute was refused as "port in use" with nothing on it. */
    setsockopt(s, SOL_SOCKET, AIS_SO_REUSE, (const char *)&one, sizeof one);
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((unsigned short)port);
    ok = bind(s, (struct sockaddr *)&addr, sizeof addr) == 0;
    SOCK_CLOSE(s);
    return ok;
}

/* TAG as one shell word: bare when it is plain, else in single quotes, so the
 * printed join command survives a paste whatever the tag holds. */
static void shell_word(const char *s, char *out, size_t outsz)
{
    size_t o = 0;
    const char *p;
    int plain = (*s != '\0');

    for (p = s; *p != '\0'; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
              *p == '_' || *p == '.' || *p == ':' || *p == '@' || *p == '%' || *p == '+' ||
              *p == '=' || *p == '/' || *p == '-' || (unsigned char)*p >= 0x80))
            plain = 0;
    if (plain) {
        snprintf(out, outsz, "%s", s);
        return;
    }
    if (outsz < 3) { if (outsz) out[0] = '\0'; return; }
    out[o++] = '\'';
    for (p = s; *p != '\0' && o + 6 < outsz; p++) {
        if (*p == '\'') { memcpy(out + o, "'\\''", 4); o += 4; }
        else out[o++] = *p;
    }
    out[o++] = '\'';
    out[o] = '\0';
}

static const char TAG_REFUSED[] =
    "sync: --just takes one tag of at most 255 bytes: no blank, comma or '|',\n"
    "      no leading '-', and not a due: tag\n";

/* What a tag sync is about to send from here, said BEFORE anything connects. */
static void tag_announce(ais *a, const char *tag)
{
    long n = 0, locked = 0;

    if (sync_tag_count(a, tag, &n, &locked) != 0)
        return;
    printf("Tag %s: %ld item%s here %s to the other device, and its items under the tag come here.\n"
           "Nothing is deleted on either device.",
           tag, n, n == 1 ? "" : "s", n == 1 ? "goes" : "go");
    if (locked > 0)
        printf(" %ld locked item%s here.", locked, locked == 1 ? " stays" : "s stay");
    printf("\n\n");
}

static int serve_lan_core(ais *a, int port, int timeout_s, int bidir, const char *tag) {
    char token[33], ip[64];
    sync_tag_stats st = { 0, 0, 0 };

    if (tag != NULL && !ais_scope_key_ok(tag)) {
        fputs(TAG_REFUSED, stderr);
        return -1;
    }

#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);                  /* a peer that vanishes mid-write must not kill us */
#endif
    if (aisc_token(token, sizeof token) != AISC_OK) {
        fprintf(stderr, "sync: cannot generate a token\n");
        return -1;
    }
    if (sync_local_ip(ip, sizeof ip) != 0)
        snprintf(ip, sizeof ip, "<this-device-ip>");
    if (!port_free(port)) {
        /* Before the banner: a token printed for a port another host holds
         * sends the other device to that host, which refuses it. */
        fprintf(stderr, "sync: port %d is in use (another host? pick another port)\n", port);
        aisc_wipe(token, sizeof token);
        return -1;
    }

    printf("AIS LAN sync: serving one peer for up to %ds. On the other device run:\n\n", timeout_s);
    if (tag != NULL) {
        char word[4 * AIS_KEY_NAME_MAX + 3];   /* every byte a quote: 4 each, and the pair around */
        shell_word(tag, word, sizeof word);
        printf("    ais --sync http://%s:%d --token %s --just %s\n\n", ip, port, token, word);
        tag_announce(a, tag);
    } else
        printf("    ais %s http://%s:%d --token %s\n\n",
               bidir ? "--sync" : "--import", ip, port, token);
    fflush(stdout);

    {
        int rc = (tag != NULL) ? sync_serve_tag(a, port, token, tag, timeout_s, &st)
                               : sync_serve(a, port, token, timeout_s, bidir);
        if (rc == AIS_SYNC_PARTIAL) {
            /* The peer HAS our records -- our stream went out and it merged --
             * we just never got its half back. */
            fprintf(stderr, "sync: the other device got your records, but its own did not come back.\n"
                            "      Nothing was lost. Run the same command again to finish.\n");
            aisc_wipe(token, sizeof token);
            return 1;
        }
        if (rc == AIS_SYNC_AGAIN) {
            printf("sync: exchanged with a peer. A record here outlived a delete that\n"
                   "      arrived in this round, and that news could not go out until the\n"
                   "      next one -- run the same command once more so both devices match.\n");
            aisc_wipe(token, sizeof token);
            return 2;
        }
        if (rc != 0) {
            fprintf(stderr, "sync: no peer completed (timeout, wrong token, or error)\n");
            aisc_wipe(token, sizeof token);
            return -1;
        }
    }
    aisc_wipe(token, sizeof token);
    if (tag != NULL) {
        printf("sync: tag %s: %ld sent, %ld arrived, %ld already here gained the tag. Nothing was deleted.\n",
               tag, st.sent, st.arrived, st.tagged);
        return 0;
    }
    sync_mark_peered(a);
    printf("sync: a peer pulled and merged successfully.\n");
    return 0;
}

int sync_serve_lan(ais *a, int port, int timeout_s, int bidir) {
    return serve_lan_core(a, port, timeout_s, bidir, NULL);
}

int sync_serve_lan_tag(ais *a, int port, int timeout_s, const char *tag) {
    return (tag == NULL) ? -1 : serve_lan_core(a, port, timeout_s, 1, tag);
}

static int pull_url_core(ais *a, const char *url, const char *token, int timeout_s,
                         int bidir, const char *tag) {
    char host[128];
    int port;
    sync_tag_stats st = { 0, 0, 0 };

    if (tag != NULL && !ais_scope_key_ok(tag)) {
        fputs(TAG_REFUSED, stderr);
        return -1;
    }

#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    if (!url || !token) {
        fprintf(stderr, "sync: needs <url> and --token TOKEN\n");
        return -1;
    }
    if (sync_parse_url(url, host, sizeof host, &port) != 0) {
        fprintf(stderr, "sync: bad url '%s'\n", url);
        return -1;
    }
    if (tag != NULL) {
        tag_announce(a, tag);
        fflush(stdout);
    }
    {
        int rc = (tag != NULL) ? sync_pull_tag(a, host, port, token, tag, timeout_s, &st)
                               : sync_pull(a, host, port, token, timeout_s, bidir);
        if (rc == -2) {                        /* version byte mismatch: loud, actionable */
            fprintf(stderr, "sync: the other device runs a different AIS version -- update both.\n");
            return -1;
        }
        if (rc == AIS_SYNC_PARTIAL) {
            /* Half done: this device HAS the peer's records, so it is not a
             * failure -- but the two are not converged either. */
            fprintf(stderr, "sync: got %s:%d's records, but could not send yours back.\n"
                            "      Nothing was lost. Run the same command again to finish.\n",
                    host, port);
            return 1;
        }
        if (rc != 0) {
            fprintf(stderr, "sync: exchange with %s:%d failed (wrong token, timeout, or no server there%s)\n",
                    host, port, tag ? ", or the host is not syncing this tag" : "");
            return -1;
        }
    }
    if (tag != NULL) {
        printf("sync: tag %s: %ld sent, %ld arrived, %ld already here gained the tag. Nothing was deleted.\n",
               tag, st.sent, st.arrived, st.tagged);
        return 0;
    }
    sync_mark_peered(a);
    printf("sync: %s %s:%d\n", bidir ? "converged with" : "merged from", host, port);
    return 0;
}

int sync_pull_url(ais *a, const char *url, const char *token, int timeout_s, int bidir) {
    return pull_url_core(a, url, token, timeout_s, bidir, NULL);
}

int sync_pull_url_tag(ais *a, const char *url, const char *token, int timeout_s,
                      const char *tag) {
    return (tag == NULL) ? -1 : pull_url_core(a, url, token, timeout_s, 1, tag);
}

/* ===== folder auto-sync: a framed plaintext bundle per device in a shared folder,
 * moved by an external tool (Syncthing / a cloud folder). The merge is already
 * conflict-free; this adds the FILE-LEVEL protocol: a length+checksum frame so a
 * torn/partial read is REJECTED (never merged), and a per-writer nonce so a cloned
 * device-id is detected and healed. See spec v1. ===== */

/* File frame (little-endian ints): "AISB" | ver(1) | nonce(16) | seq(8) |
 * payload_len(8) | crc32(4) | payload. Payload = sync_export_plain's bytes.
 * seq is a per-writer monotonic counter: a device that finds its own file
 * advanced past its last-written seq knows an identical clone shares its id. */
#define AIS_FRAME_HDR   41
#define AIS_FRAME_VER   1

static uint32_t crc32_of(const uint8_t *p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    size_t i; int k;
    for (i = 0; i < n; i++) {
        c ^= p[i];
        for (k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1)));
    }
    return c ^ 0xFFFFFFFFu;
}
static void put_u64le(uint8_t *p, uint64_t v) { int i; for (i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint64_t get_u64le(const uint8_t *p) { uint64_t v = 0; int i; for (i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i); return v; }
static void put_u32le(uint8_t *p, uint32_t v) { int i; for (i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint32_t get_u32le(const uint8_t *p) { uint32_t v = 0; int i; for (i = 0; i < 4; i++) v |= (uint32_t)p[i] << (8 * i); return v; }

/* The crypto module's OS randomness: /dev/urandom on Unix, rand_s on Windows.
 * A private /dev/urandom read lived here until 2026-10-08, and on Windows it
 * made every folder sync fail before it started: no device identity. */
static int rand_bytes(uint8_t *p, size_t n) {
    return aisc_random(p, n) == AISC_OK ? 0 : -1;
}
static void hexof(const uint8_t *p, size_t n, char *out) {
    static const char h[] = "0123456789abcdef";
    size_t i;
    for (i = 0; i < n; i++) { out[2 * i] = h[p[i] >> 4]; out[2 * i + 1] = h[p[i] & 15]; }
    out[2 * n] = '\0';
}
static int unhex(const char *s, uint8_t *p, size_t n) {
    size_t i;
    for (i = 0; i < 2 * n; i++) {
        char c = s[i]; int v;
        if (c >= '0' && c <= '9') v = c - '0';
        else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
        else return -1;
        if (i & 1) p[i / 2] |= (uint8_t)v; else p[i / 2] = (uint8_t)(v << 4);
    }
    return 0;
}

/* A device-id filename is exactly 16 lowercase-hex chars + ".aisb" (21 chars). */
static int is_bundle_name(const char *name) {
    size_t i;
    if (strlen(name) != 21) return 0;
    for (i = 0; i < 16; i++)
        if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f')))
            return 0;
    return strcmp(name + 16, ".aisb") == 0;
}

/* This device's sync identity, persisted in <index>/syncid as "id nonce seq". */
struct sync_ident { char id[17]; uint8_t nonce[16]; uint64_t seq; };

static int ident_save(ais *a, const struct sync_ident *s) {
    char path[AIS_PATH_MAX], tmp[AIS_PATH_MAX], noncehex[33];
    FILE *f;
    hexof(s->nonce, 16, noncehex);
    if (snprintf(path, sizeof path, "%s/syncid", a->dir) >= (int)sizeof path) return -1;
    if (snprintf(tmp, sizeof tmp, "%s/syncid.tmp", a->dir) >= (int)sizeof tmp) return -1;
    f = fopen(tmp, "w");
    if (f == NULL) return -1;
    fprintf(f, "%s %s %llu\n", s->id, noncehex, (unsigned long long)s->seq);
    if (fclose(f) != 0) { remove(tmp); return -1; }
    if (rename(tmp, path) != 0) { remove(tmp); return -1; }
    return 0;
}
static int ident_new(ais *a, struct sync_ident *s) {
    uint8_t idb[8];
    if (rand_bytes(idb, 8) != 0 || rand_bytes(s->nonce, 16) != 0) return -1;
    hexof(idb, 8, s->id);
    s->seq = 0;
    return ident_save(a, s);
}
static int ident_load(ais *a, struct sync_ident *s) {
    char path[AIS_PATH_MAX], idbuf[32], noncehex[64];
    unsigned long long seq = 0;
    FILE *f;
    if (snprintf(path, sizeof path, "%s/syncid", a->dir) >= (int)sizeof path) return -1;
    f = fopen(path, "r");
    if (f != NULL) {
        int ok = (fscanf(f, "%31s %63s %llu", idbuf, noncehex, &seq) >= 2)
                 && strlen(idbuf) == 16 && strlen(noncehex) == 32
                 && unhex(noncehex, s->nonce, 16) == 0;
        fclose(f);
        if (ok) { memcpy(s->id, idbuf, 17); s->seq = (uint64_t)seq; return 0; }
        /* malformed: regenerate below */
    }
    return ident_new(a, s);
}

/* Public thin wrappers (mainly for tests to inspect/force identity). */
int sync_device_id(ais *a, char *id_hex, size_t idsz, uint8_t nonce[16]) {
    struct sync_ident s;
    if (!a || !id_hex || idsz < 17 || !nonce) return -1;
    if (ident_load(a, &s) != 0) return -1;
    memcpy(id_hex, s.id, 17);
    memcpy(nonce, s.nonce, 16);
    return 0;
}
int sync_device_new(ais *a, char *id_hex, size_t idsz, uint8_t nonce[16]) {
    struct sync_ident s;
    if (!a || !id_hex || idsz < 17 || !nonce) return -1;
    if (ident_new(a, &s) != 0) return -1;
    memcpy(id_hex, s.id, 17);
    memcpy(nonce, s.nonce, 16);
    return 0;
}

int sync_export_framed(ais *a, const uint8_t nonce[16], uint64_t seq,
                       uint8_t **out, size_t *out_len) {
    uint8_t *payload = NULL, *buf;
    size_t plen = 0, total;
    if (!a || !nonce || !out || !out_len) return -1;
    if (sync_export_plain(a, &payload, &plen) != 0) return -1;
    total = AIS_FRAME_HDR + plen;
    buf = malloc(total);
    if (buf == NULL) { free(payload); return -1; }
    memcpy(buf, "AISB", 4);
    buf[4] = AIS_FRAME_VER;
    memcpy(buf + 5, nonce, 16);
    put_u64le(buf + 21, seq);
    put_u64le(buf + 29, (uint64_t)plen);
    put_u32le(buf + 37, crc32_of(payload, plen));
    memcpy(buf + AIS_FRAME_HDR, payload, plen);
    free(payload);
    *out = buf;
    *out_len = total;
    return 0;
}

/* Verify the frame and merge the payload. REJECTS (-1) a short/truncated/corrupt
 * file wholesale before a byte reaches the merge (the core B2 guarantee). -2 on an
 * unknown frame version. On success NONCE_OUT / SEQ_OUT (if given) get the writer's. */
int sync_import_framed(ais *a, const uint8_t *data, size_t len,
                       uint8_t nonce_out[16], uint64_t *seq_out) {
    uint64_t plen;
    if (!a || !data) return -1;
    if (len < AIS_FRAME_HDR) return -1;                 /* too short to be a frame */
    if (memcmp(data, "AISB", 4) != 0) return -1;        /* not our magic */
    if (data[4] != AIS_FRAME_VER) return -2;            /* unknown frame version */
    plen = get_u64le(data + 29);
    if (plen != (uint64_t)(len - AIS_FRAME_HDR)) return -1;   /* truncated/partial */
    if (crc32_of(data + AIS_FRAME_HDR, (size_t)plen) != get_u32le(data + 37))
        return -1;                                       /* corrupt payload */
    if (nonce_out) memcpy(nonce_out, data + 5, 16);
    if (seq_out) *seq_out = get_u64le(data + 21);
    return sync_import_plain(a, data + AIS_FRAME_HDR, (size_t)plen);
}

/* Read a whole file into a malloc'd buffer (caller frees). 0 on success. */
static int read_file(const char *path, uint8_t **out, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    long sz;
    uint8_t *buf;
    if (f == NULL) return -1;
    if (fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return -1; }
    if ((size_t)sz > AIS_SYNC_MAX_BLOB + AIS_FRAME_HDR + 4096) { fclose(f); return -1; }
    buf = malloc((size_t)sz ? (size_t)sz : 1);
    if (buf == NULL) { fclose(f); return -1; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(buf); return -1; }
    fclose(f);
    *out = buf;
    *out_len = (size_t)sz;
    return 0;
}

/* Read a bundle file's writer-nonce + seq from its header (for clone detection). 0 if
 * a valid frame header was read, -1 otherwise (missing / not a frame). */
static int read_frame_meta(const char *path, uint8_t nonce[16], uint64_t *seq) {
    FILE *f = fopen(path, "rb");
    uint8_t hdr[AIS_FRAME_HDR];
    if (f == NULL) return -1;
    if (fread(hdr, 1, AIS_FRAME_HDR, f) != AIS_FRAME_HDR) { fclose(f); return -1; }
    fclose(f);
    if (memcmp(hdr, "AISB", 4) != 0 || hdr[4] != AIS_FRAME_VER) return -1;
    memcpy(nonce, hdr + 5, 16);
    if (seq) *seq = get_u64le(hdr + 21);
    return 0;
}

/* Atomically write DATA to PATH: tmp -> fsync -> rename -> fsync(dir). */
static int atomic_write(const char *dir, const char *path, const uint8_t *data, size_t len) {
    char tmp[AIS_PATH_MAX];
    FILE *f;
    int dfd;
    if (snprintf(tmp, sizeof tmp, "%s.tmp", path) >= (int)sizeof tmp) return -1;
    f = fopen(tmp, "wb");
    if (f == NULL) return -1;
    if (fwrite(data, 1, len, f) != len) { fclose(f); remove(tmp); return -1; }
    if (fflush(f) != 0 || fsync(fileno(f)) != 0) { fclose(f); remove(tmp); return -1; }
    if (fclose(f) != 0) { remove(tmp); return -1; }
    if (rename(tmp, path) != 0) { remove(tmp); return -1; }
    dfd = open(dir, O_RDONLY);
    if (dfd >= 0) { fsync(dfd); close(dfd); }
    return 0;
}

/* Folders this device has already synced with, one absolute path per line in
 * INDEX/foldsync. Tells "a folder I have never used" (fine, first pass) apart from
 * "the folder I have been backing up to, which no longer holds my bundle" (an
 * unmounted drive, a wiped share, a replaced USB stick). Existence cannot make that
 * distinction: an unmounted drive's mount point is an ordinary empty directory,
 * exactly what a working folder looks like on day one. */
/* The canonical path, or "" when it cannot be trusted as a key. A path that does not
 * resolve, or that contains the newline this file uses as its separator, is not
 * remembered: a memory that can match the WRONG folder is worse than none. (realpath's
 * contract is a PATH_MAX buffer; AIS_PATH_MAX is PATH_MAX here, and the guard below
 * keeps that from drifting.) */
static void fold_canon(const char *folder, char *out, size_t outsz)
{
    char buf[AIS_PATH_MAX];

    out[0] = '\0';
    if (AIS_PATH_MAX < 4096)
        return;
    if (realpath(folder, buf) == NULL)
        return;
    if (strchr(buf, '\n') != NULL)
        return;
    snprintf(out, outsz, "%s", buf);
}

static int fold_known(const ais *a, const char *canon)
{
    char path[AIS_PATH_MAX], line[AIS_PATH_MAX];
    FILE *f;
    int found = 0;

    if (canon[0] == '\0')
        return 0;
    if (snprintf(path, sizeof path, "%s/foldsync", a->dir) >= (int)sizeof path)
        return 0;
    f = fopen(path, "r");
    if (f == NULL)
        return 0;
    while (!found && fgets(line, sizeof line, f) != NULL) {
        char *nl = strchr(line, '\n');
        if (nl != NULL) *nl = '\0';
        if (strcmp(line, canon) == 0) found = 1;
    }
    fclose(f);
    return found;
}

static void fold_remember(const ais *a, const char *canon)
{
    char path[AIS_PATH_MAX];
    FILE *f;

    if (canon[0] == '\0' || fold_known(a, canon))
        return;
    if (snprintf(path, sizeof path, "%s/foldsync", a->dir) >= (int)sizeof path)
        return;
    f = fopen(path, "a");
    if (f == NULL)
        return;                                /* best effort: this is a warning aid */
    fprintf(f, "%s\n", canon);
    fclose(f);
}

/* Does FOLDER hold any device bundle at all? */
static int folder_has_bundle(const char *folder)
{
    DIR *d = opendir(folder);
    struct dirent *de;
    int found = 0;

    if (d == NULL)
        return -1;
    while (!found && (de = readdir(d)) != NULL)
        if (is_bundle_name(de->d_name))
            found = 1;
    closedir(d);
    return found;
}

/* One folder-sync pass. Import every well-formed peer bundle, then (re)write our own
 * <id>.aisb atomically. Heals a device-id clone: if our own file carries a nonce that
 * isn't ours, a sibling device shares our id, so regenerate ours.
 * Returns 0 or one of the AIS_FOLDER_* codes in sync.h. */
int sync_folder_once(ais *a, const char *folder)
{
    return sync_folder_once_force(a, folder, 0);
}

int sync_folder_once_force(ais *a, const char *folder, int force) {
    struct sync_ident s;
    char own_name[32], own_path[AIS_PATH_MAX], canon[AIS_PATH_MAX];
    uint8_t fnonce[16];
    uint64_t fseq = 0;
    uint8_t *bundle = NULL;
    size_t blen = 0;
    DIR *d;
    struct dirent *de;
    int rc = -1;
    int seen = 0, took = 0, newer = 0, bad = 0;   /* what the import pass met */
    int rc_import = 0;                            /* held until our own bundle is written */

    if (!a || !folder) return -1;
    {
        /* The folder must ALREADY exist. Creating it turns a typo, or an SD card
         * that is not mounted, into a brand-new empty directory this device
         * "syncs" with forever, reporting success while nothing ever arrives from
         * the other side. Sync is the backup here, so a silent no-op is the worst
         * outcome available. */
        struct stat st;
        if (stat(folder, &st) != 0)
            /* Only ENOENT means "not there". EACCES, ELOOP, EIO and ENOTCONN from a
             * stale FUSE mount are real conditions with real remedies, and telling
             * that user to create a folder that exists sends them the wrong way. */
            return (errno == ENOENT) ? AIS_FOLDER_MISSING : AIS_FOLDER_STAT;
        if (!S_ISDIR(st.st_mode))
            return AIS_FOLDER_NOTDIR;
    }
    if (ident_load(a, &s) != 0) return -1;
    snprintf(own_name, sizeof own_name, "%s.aisb", s.id);
    snprintf(own_path, sizeof own_path, "%s/%s", folder, own_name);

    /* The folder exists and is a directory -- which is also true of an unmounted
     * drive's mount point and of a share somebody emptied. If we have synced here
     * before, it must still hold at least one device bundle. ANY bundle, deliberately,
     * not this device's own: our own file's name follows our device id, and the
     * clone-heal below changes that id whenever a copied index turns up, which the
     * recommended whole-directory Syncthing setup makes an ordinary event. An empty
     * folder is the signal to trust -- it is what a wipe, an unmounted drive, and a
     * mount point that has had a filesystem mounted over it all look like. */
    fold_canon(folder, canon, sizeof canon);
    if (!force && fold_known(a, canon)) {
        int has = folder_has_bundle(folder);
        if (has < 0)
            return AIS_FOLDER_STAT;      /* unreadable: errno says why, not "failed" */
        if (has == 0)
            return AIS_FOLDER_STRANGER;
    }

    /* Clone heal: our own file was written either by a DIFFERENT nonce (another device
     * cloned our id after we diverged) or by our SAME nonce but advanced PAST our last
     * write (a bit-identical clone that copied our whole identity). Either way a sibling
     * shares our id and would clobber us: take a fresh identity. */
    if (read_frame_meta(own_path, fnonce, &fseq) == 0) {
        int diff_nonce = memcmp(fnonce, s.nonce, 16) != 0;
        if (diff_nonce || fseq > s.seq) {
            if (ident_new(a, &s) != 0) { debug("folder sync: could not renew the device identity"); return -1; }
            snprintf(own_name, sizeof own_name, "%s.aisb", s.id);
            snprintf(own_path, sizeof own_path, "%s/%s", folder, own_name);
        }
    }

    /* Import pass: every well-formed peer bundle (skip our own; skip corrupt/partial). */
    d = opendir(folder);
    if (d == NULL) return -1;
    while ((de = readdir(d)) != NULL) {
        char path[AIS_PATH_MAX];
        uint8_t *buf = NULL;
        size_t n = 0;
        struct stat st;
        if (!is_bundle_name(de->d_name) || strcmp(de->d_name, own_name) == 0)
            continue;
        if (snprintf(path, sizeof path, "%s/%s", folder, de->d_name) >= (int)sizeof path)
            continue;
        if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode))
            continue;                              /* skip symlinks / non-regular */
        if (read_file(path, &buf, &n) == 0) {
            int irc = sync_import_framed(a, buf, n, NULL, NULL);
            free(buf);
            seen++;
            if (irc == 0)       took++;
            else if (irc == -2) newer++;    /* a peer on a build this one does not know */
            else                bad++;      /* partial or corrupt: it may be mid-write */
        }
    }
    closedir(d);

    /* Say what was NOT read. Discarding this was the failure doc/SYNC.md names as
     * the one you cannot notice until you need the data: a folder holding only
     * bundles from a newer build, or only corrupt ones, reported "synced" and
     * imported nothing. A staggered rollout to a group of testers is exactly how
     * the newer-build case arrives. */
    if (newer > 0)
        fprintf(stderr, "sync: %d bundle%s here came from a NEWER ais; update this device "
                        "or its records will not arrive\n", newer, newer == 1 ? "" : "s");
    if (bad > 0)
        fprintf(stderr, "sync: %d bundle%s could not be read (partial or damaged); "
                        "the next pass retries\n", bad, bad == 1 ? "" : "s");
    if (seen > 0 && took == 0)
        rc_import = (newer > 0) ? AIS_FOLDER_PEERNEW : AIS_FOLDER_UNREADABLE;

    /* Export pass. The advanced seq is saved BEFORE the bundle that carries it:
     * stopped between the two, the other order leaves a bundle ahead of our own
     * syncid, which the next pass reads as a clone and changes our identity. */
    s.seq += 1;
    if (ident_save(a, &s) != 0) return -1;
    if (sync_export_framed(a, s.nonce, s.seq, &bundle, &blen) != 0) return -1;
    rc = atomic_write(folder, own_path, bundle, blen);
    free(bundle);
    if (rc != 0)
        return AIS_FOLDER_NOWRITE;   /* read-only remount, full disk: imports already applied */
    fold_remember(a, canon);
    return rc_import;                /* not 0: our bundle is out, nothing of theirs came in */
}

#else  /* no crypto module: transport unavailable */

int sync_export_plain(ais *a, uint8_t **out, size_t *out_len)
{
    (void)a; (void)out; (void)out_len;
    return -1;
}
int sync_import_plain(ais *a, const uint8_t *data, size_t len)
{
    (void)a; (void)data; (void)len;
    return -1;
}
int sync_export_sealed(ais *a, const char *token, uint8_t **out, size_t *out_len)
{
    (void)a; (void)token; (void)out; (void)out_len;
    return -1;
}
int sync_import_sealed(ais *a, const char *token, const uint8_t *sealed, size_t len)
{
    (void)a; (void)token; (void)sealed; (void)len;
    return -1;
}
int sync_serve(ais *a, int port, const char *token, int timeout_s, int bidir)
{
    (void)a; (void)port; (void)token; (void)timeout_s; (void)bidir;
    return -1;
}
int sync_pull(ais *a, const char *host, int port, const char *token, int timeout_s, int bidir)
{
    (void)a; (void)host; (void)port; (void)token; (void)timeout_s; (void)bidir;
    return -1;
}
int sync_serve_lan(ais *a, int port, int timeout_s, int bidir)
{
    (void)a; (void)port; (void)timeout_s; (void)bidir;
    fprintf(stderr, "sync: this build lacks LAN sync support (needs the crypto module)\n");
    return -1;
}
int sync_pull_url(ais *a, const char *url, const char *token, int timeout_s, int bidir)
{
    (void)a; (void)url; (void)token; (void)timeout_s; (void)bidir;
    fprintf(stderr, "sync: this build lacks LAN sync support (needs the crypto module)\n");
    return -1;
}
int sync_tag_token(const char *token, const char *tag, char *out, size_t outsz)
{ (void)token; (void)tag; (void)out; (void)outsz; return -1; }
int sync_tag_count(ais *a, const char *tag, long *records, long *locked)
{ (void)a; (void)tag; (void)records; (void)locked; return -1; }
int sync_export_plain_tag(ais *a, const char *tag, uint8_t **out, size_t *out_len, long *records)
{ (void)a; (void)tag; (void)out; (void)out_len; (void)records; return -1; }
int sync_import_plain_tag(ais *a, const char *tag, const uint8_t *data, size_t len,
                          long *created, long *tagged)
{ (void)a; (void)tag; (void)data; (void)len; (void)created; (void)tagged; return -1; }
int sync_serve_tag(ais *a, int port, const char *token, const char *tag, int timeout_s,
                   sync_tag_stats *st)
{ (void)a; (void)port; (void)token; (void)tag; (void)timeout_s; (void)st; return -1; }
int sync_pull_tag(ais *a, const char *host, int port, const char *token, const char *tag,
                  int timeout_s, sync_tag_stats *st)
{ (void)a; (void)host; (void)port; (void)token; (void)tag; (void)timeout_s; (void)st; return -1; }
int sync_serve_lan_tag(ais *a, int port, int timeout_s, const char *tag)
{
    (void)a; (void)port; (void)timeout_s; (void)tag;
    fprintf(stderr, "sync: this build lacks LAN sync support (needs the crypto module)\n");
    return -1;
}
int sync_pull_url_tag(ais *a, const char *url, const char *token, int timeout_s, const char *tag)
{
    (void)a; (void)url; (void)token; (void)timeout_s; (void)tag;
    fprintf(stderr, "sync: this build lacks LAN sync support (needs the crypto module)\n");
    return -1;
}
int sync_export_framed(ais *a, const uint8_t nonce[16], uint64_t seq, uint8_t **out, size_t *out_len)
{ (void)a; (void)nonce; (void)seq; (void)out; (void)out_len; return -1; }
int sync_import_framed(ais *a, const uint8_t *data, size_t len, uint8_t nonce_out[16], uint64_t *seq_out)
{ (void)a; (void)data; (void)len; (void)nonce_out; (void)seq_out; return -1; }
int sync_device_id(ais *a, char *id_hex, size_t idsz, uint8_t nonce[16])
{ (void)a; (void)id_hex; (void)idsz; (void)nonce; return -1; }
int sync_device_new(ais *a, char *id_hex, size_t idsz, uint8_t nonce[16])
{ (void)a; (void)id_hex; (void)idsz; (void)nonce; return -1; }
int sync_folder_once(ais *a, const char *folder)
{ (void)a; (void)folder; fprintf(stderr, "sync: this build lacks folder sync (needs the crypto module)\n"); return -1; }
int sync_folder_once_force(ais *a, const char *folder, int force)
{ (void)force; return sync_folder_once(a, folder); }

#endif
