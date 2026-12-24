/* key.c -- key encoding and shard prefix. See key.h. Pure, no allocation.
 *
 * Deliberately locale-INDEPENDENT. ctype.h answers about bytes >= 0x80 according
 * to the current locale, and the two libcs disagree: glibc in the C locale calls
 * none of them control characters, while BSD (macOS) in a UTF-8 locale calls
 * 0x80-0x9F control, which is where UTF-8 continuation bytes live. So "ключ"
 * encoded to one name on Linux and another on macOS, the same key was filed
 * under two names across a mesh, and recall on macOS returned nothing. The rule
 * this file implements is spelled out here: ASCII, and a fold table of its own. */
#include <string.h>

#include "common.h"       /* AIS_KEY_NAME_MAX */
#include "key.h"

/* FOLD 0 lowercases ASCII alone: key_encode_v1. */
static int key_encode_fold(const char *key, char *out, size_t outsz, int fold)
{
    size_t i = 0;
    const unsigned char *p = (const unsigned char *)key;

    if (key == NULL || outsz == 0)
        return -1;
    for (; *p != '\0' && i + 1 < outsz; p++) {
        unsigned char c = *p;
        /* Map to '_' anything unsafe: a key must be one store line-field (no
         * '|') AND one path component idx/<p>/<key> (no '/', '\\', space, ctrl). */
        if (c == ' ' || c == '|' || c == '/' || c == '\\' || c < 0x20 || c == 0x7F)
            out[i++] = '_';
        /* A leading dot only: the prefix is the first two encoded chars, so
         * "../../x" would encode to "..___x", take the prefix "..", and file
         * the posting one directory above idx/. Interior dots are common and
         * safe ("result.length"). */
        else if (c == '.' && i == 0)
            out[i++] = '_';
        else if (c < 0x80)
            out[i++] = (char)((c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c);
        else {                        /* one character, as long folded as it was */
            char low[4];
            int len, k;
            unsigned long u = key_utf8_cp((const char *)p, &len);
            int same = !fold || len == 1 || key_utf8_put(key_fold_cp(u), low) != len;
            for (k = 0; k < len && i + 1 < outsz; k++)
                out[i++] = same ? (char)p[k] : low[k];
            p += len - 1;
        }
    }
    out[i] = '\0';
    return (i == 0) ? -1 : 0;
}

int key_encode(const char *key, char *out, size_t outsz)
{
    return key_encode_fold(key, out, outsz, 1);
}

int key_encode_v1(const char *key, char *out, size_t outsz)
{
    return key_encode_fold(key, out, outsz, 0);
}

int key_beyond_ascii(const char *s)
{
    while (*s != '\0' && (unsigned char)*s < 0x80)
        s++;
    return *s != '\0';
}

int key_is_one(const char *key)
{
    return key != NULL && key[0] != '\0' && key[0] != '-' &&
           strlen(key) <= AIS_KEY_NAME_MAX && strpbrk(key, " \t\r\n,|") == NULL;
}

int key_prefix(const char *enc, char *out, size_t outsz)
{
    unsigned char c0;
    size_t n;

    if (enc == NULL || enc[0] == '\0' || outsz < 2)
        return -1;
    c0 = (unsigned char)enc[0];
    if (c0 < 0x80) {
        /* ASCII: one char if the key is a single char, else the first two. */
        n = (enc[1] == '\0' || outsz < 3) ? 1 : 2;
        if (AIS_SHARD_CHARS && n == 2) {
            int len;
            key_utf8_cp(enc + 1, &len);
            if (1 + (size_t)len < outsz)
                n = 1 + (size_t)len;
        }
    } else {
        /* Non-ASCII: the whole FIRST CHARACTER, however many bytes it takes.
         *
         * Two bytes is the first character only up to U+07FF. For a three-byte
         * character (CJK, and most of what is not Latin or Cyrillic) two bytes
         * is a TRUNCATED sequence, so the shard directory's name was not valid
         * UTF-8 -- which Linux accepts and APFS refuses. On macOS and iOS the
         * mkdir failed, the posting was never written, and the key recalled
         * nothing: an index full of Japanese keys was readable on one of the
         * user's devices and silently empty on another.
         *
         * ASCII keeps its two-character prefix, and so does every two-byte
         * character, so no index that works today changes shape. An index with
         * three-byte keys made before this needs one --compact, which rebuilds
         * idx/ from the store. */
        n = (c0 >= 0xF0) ? 4 : (c0 >= 0xE0) ? 3 : 2;
        while (n > 1 && (size_t)n >= outsz)
            n--;                              /* never overrun the caller's buffer */
        {   /* a malformed sequence: keep only the bytes that are actually there */
            size_t k;
            for (k = 1; k < n; k++)
                if (((unsigned char)enc[k] & 0xC0) != 0x80) { n = k; break; }
        }
    }
    memcpy(out, enc, n);
    out[n] = '\0';
    return 0;
}

/* NTFS's reserved bytes, all below 0x40, so U+F000 + c is EF 80 (0x80 | c). */
static int key_fs_reserved(unsigned char c)
{
    return c == ':' || c == '<' || c == '>' || c == '"' || c == '?' || c == '*';
}

int key_fsname_win(const char *enc, char *out, size_t outsz)
{
    const unsigned char *p = (const unsigned char *)enc;
    size_t i = 0;

    if (enc == NULL || outsz == 0)
        return -1;
    for (; *p != '\0'; p++) {
        if (key_fs_reserved(*p)) {
            if (i + 4 > outsz)
                return -1;
            out[i++] = (char)0xEF;
            out[i++] = (char)0x80;
            out[i++] = (char)(0x80 | *p);
        } else {
            if (i + 2 > outsz)
                return -1;
            out[i++] = (char)*p;
        }
    }
    out[i] = '\0';
    return 0;
}

int key_fsdecode_win(const char *name, char *out, size_t outsz)
{
    const unsigned char *p = (const unsigned char *)name;
    size_t i = 0;

    if (name == NULL || outsz == 0)
        return -1;
    for (; *p != '\0'; p++) {
        if (i + 2 > outsz)
            return -1;
        if (p[0] == 0xEF && p[1] == 0x80 && key_fs_reserved((unsigned char)(p[2] & 0x3F))
            && (p[2] & 0xC0) == 0x80) {
            out[i++] = (char)(p[2] & 0x3F);
            p += 2;
        } else {
            out[i++] = (char)*p;
        }
    }
    out[i] = '\0';
    return 0;
}

#ifdef _WIN32
int key_fsname(const char *enc, char *out, size_t outsz)
{
    return key_fsname_win(enc, out, outsz);
}

int key_fsdecode(const char *name, char *out, size_t outsz)
{
    return key_fsdecode_win(name, out, outsz);
}
#else
int key_fsname(const char *enc, char *out, size_t outsz)
{
    if (enc == NULL || outsz == 0 || strlen(enc) + 1 > outsz)
        return -1;
    memcpy(out, enc, strlen(enc) + 1);
    return 0;
}

int key_fsdecode(const char *name, char *out, size_t outsz)
{
    return key_fsname(name, out, outsz);
}
#endif

/* ---- case folding for matching -------------------------------------------- */

unsigned long key_utf8_cp(const char *s, int *len)
{
    const unsigned char *u = (const unsigned char *)s;
    unsigned long c;
    int n, i;

    if (u[0] < 0x80)       { *len = 1; return u[0]; }
    else if ((u[0] & 0xE0) == 0xC0) { n = 2; c = u[0] & 0x1F; }
    else if ((u[0] & 0xF0) == 0xE0) { n = 3; c = u[0] & 0x0F; }
    else if ((u[0] & 0xF8) == 0xF0) { n = 4; c = u[0] & 0x07; }
    else                   { *len = 1; return u[0]; }   /* a stray byte: itself */
    for (i = 1; i < n; i++) {
        if ((u[i] & 0xC0) != 0x80) { *len = 1; return u[0]; }  /* truncated */
        c = (c << 6) | (u[i] & 0x3F);
    }
    *len = n;
    return c;
}

int key_utf8_put(unsigned long c, char *out)
{
    if (c < 0x80)      { out[0] = (char)c; return 1; }
    if (c < 0x800)     { out[0] = (char)(0xC0 | (c >> 6));
                         out[1] = (char)(0x80 | (c & 0x3F)); return 2; }
    if (c < 0x10000)   { out[0] = (char)(0xE0 | (c >> 12));
                         out[1] = (char)(0x80 | ((c >> 6) & 0x3F));
                         out[2] = (char)(0x80 | (c & 0x3F)); return 3; }
    out[0] = (char)(0xF0 | (c >> 18));
    out[1] = (char)(0x80 | ((c >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((c >> 6) & 0x3F));
    out[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}

/* Every Latin, Greek and Cyrillic capital (U+0080-024F, 0370-052F, 1E00-1EFF)
 * whose small letter takes as many bytes: LO to HI in steps of STEP, DELTA away
 * (Unicode's simple lowercase). Ascending. A key's name on disk follows from it, so
 * a row added later needs idx/ re-filed again (compact_refold). */
static const struct { unsigned short lo, hi, step; short delta; } key_folds[] = {
    { 0xc0, 0xd6, 1, 32 }, { 0xd8, 0xde, 1, 32 }, { 0x100, 0x12e, 2, 1 },
    { 0x132, 0x136, 2, 1 }, { 0x139, 0x147, 2, 1 }, { 0x14a, 0x176, 2, 1 },
    { 0x178, 0x178, 1, -121 }, { 0x179, 0x17d, 2, 1 }, { 0x181, 0x181, 1, 210 },
    { 0x182, 0x184, 2, 1 }, { 0x186, 0x186, 1, 206 }, { 0x187, 0x187, 1, 1 },
    { 0x189, 0x18a, 1, 205 }, { 0x18b, 0x18b, 1, 1 }, { 0x18e, 0x18e, 1, 79 },
    { 0x18f, 0x18f, 1, 202 }, { 0x190, 0x190, 1, 203 }, { 0x191, 0x191, 1, 1 },
    { 0x193, 0x193, 1, 205 }, { 0x194, 0x194, 1, 207 }, { 0x196, 0x196, 1, 211 },
    { 0x197, 0x197, 1, 209 }, { 0x198, 0x198, 1, 1 }, { 0x19c, 0x19c, 1, 211 },
    { 0x19d, 0x19d, 1, 213 }, { 0x19f, 0x19f, 1, 214 }, { 0x1a0, 0x1a4, 2, 1 },
    { 0x1a6, 0x1a6, 1, 218 }, { 0x1a7, 0x1a7, 1, 1 }, { 0x1a9, 0x1a9, 1, 218 },
    { 0x1ac, 0x1ac, 1, 1 }, { 0x1ae, 0x1ae, 1, 218 }, { 0x1af, 0x1af, 1, 1 },
    { 0x1b1, 0x1b2, 1, 217 }, { 0x1b3, 0x1b5, 2, 1 }, { 0x1b7, 0x1b7, 1, 219 },
    { 0x1b8, 0x1b8, 1, 1 }, { 0x1bc, 0x1bc, 1, 1 }, { 0x1c4, 0x1c4, 1, 2 },
    { 0x1c5, 0x1c5, 1, 1 }, { 0x1c7, 0x1c7, 1, 2 }, { 0x1c8, 0x1c8, 1, 1 },
    { 0x1ca, 0x1ca, 1, 2 }, { 0x1cb, 0x1db, 2, 1 }, { 0x1de, 0x1ee, 2, 1 },
    { 0x1f1, 0x1f1, 1, 2 }, { 0x1f2, 0x1f4, 2, 1 }, { 0x1f6, 0x1f6, 1, -97 },
    { 0x1f7, 0x1f7, 1, -56 }, { 0x1f8, 0x21e, 2, 1 }, { 0x220, 0x220, 1, -130 },
    { 0x222, 0x232, 2, 1 }, { 0x23b, 0x23b, 1, 1 }, { 0x23d, 0x23d, 1, -163 },
    { 0x241, 0x241, 1, 1 }, { 0x243, 0x243, 1, -195 }, { 0x244, 0x244, 1, 69 },
    { 0x245, 0x245, 1, 71 }, { 0x246, 0x24e, 2, 1 }, { 0x370, 0x372, 2, 1 },
    { 0x376, 0x376, 1, 1 }, { 0x37f, 0x37f, 1, 116 }, { 0x386, 0x386, 1, 38 },
    { 0x388, 0x38a, 1, 37 }, { 0x38c, 0x38c, 1, 64 }, { 0x38e, 0x38f, 1, 63 },
    { 0x391, 0x3a1, 1, 32 }, { 0x3a3, 0x3ab, 1, 32 }, { 0x3cf, 0x3cf, 1, 8 },
    { 0x3d8, 0x3ee, 2, 1 }, { 0x3f4, 0x3f4, 1, -60 }, { 0x3f7, 0x3f7, 1, 1 },
    { 0x3f9, 0x3f9, 1, -7 }, { 0x3fa, 0x3fa, 1, 1 }, { 0x3fd, 0x3ff, 1, -130 },
    { 0x400, 0x40f, 1, 80 }, { 0x410, 0x42f, 1, 32 }, { 0x460, 0x480, 2, 1 },
    { 0x48a, 0x4be, 2, 1 }, { 0x4c0, 0x4c0, 1, 15 }, { 0x4c1, 0x4cd, 2, 1 },
    { 0x4d0, 0x52e, 2, 1 }, { 0x1e00, 0x1e94, 2, 1 }, { 0x1ea0, 0x1efe, 2, 1 },
};

unsigned long key_fold_cp(unsigned long c)
{
    int lo = 0, hi = (int)(sizeof key_folds / sizeof key_folds[0]) - 1;

    if (c < 0x80)
        return (c >= 'A' && c <= 'Z') ? c + 32 : c;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (c < key_folds[mid].lo)
            hi = mid - 1;
        else if (c > key_folds[mid].hi)
            lo = mid + 1;
        else
            return (c - key_folds[mid].lo) % key_folds[mid].step != 0
                 ? c : (unsigned long)((long)c + key_folds[mid].delta);
    }
    return c;
}
