/* key.h -- key encoding and the navigable shard prefix.
 *
 * Encoding lowercases the key and maps every unsafe character to '_' -- space,
 * control chars and 0x7F, '|' (the store field delimiter), '/' and '\' (path
 * separators), and a leading '.' -- so a key is one store field and one safe path
 * component. The shard prefix is the first two ASCII characters or the whole
 * first non-ASCII character (key_prefix), giving the
 * layout idx/<p>/<key>: `ls idx/a/` shows the keys beginning with 'a'. Nothing
 * is hashed.
 *
 * Pure functions: no allocation, bounded buffers supplied by the caller.
 */
#ifndef AIS_KEY_H
#define AIS_KEY_H

#include <stddef.h>

/* 1: a shard is named by whole characters, "hô" for "hôtel". Apple's file system
 * refuses the half of one that two bytes leave there. The others keep the name every
 * release has used. A build may set it to test the one on the other. */
#ifndef AIS_SHARD_CHARS
#ifdef __APPLE__
#define AIS_SHARD_CHARS 1
#else
#define AIS_SHARD_CHARS 0
#endif
#endif

/* the longest shard name (a letter and 4 bytes of one character) plus its NUL */
#define AIS_PREFIX_MAX 6

/* Encode KEY into OUT (size OUTSZ): lowercase (key_fold_cp); space, control, 0x7F,
 * '|', '/', '\' and a leading '.' all map to '_'. As many bytes as KEY, truncated to
 * fit OUT (always NUL-terminated). Returns 0 on success, -1 if KEY encodes empty
 * (nothing to file under). */
int key_encode(const char *key, char *out, size_t outsz);

/* The name releases up to 0.3.48 gave KEY: ASCII lowercased alone. The two differ
 * for a key with any other capital, which such a release still sends in a sync and
 * an index it wrote is filed under. */
int key_encode_v1(const char *key, char *out, size_t outsz);

/* Is KEY one tag as a person may type it: not empty, at most AIS_KEY_NAME_MAX bytes,
 * no blank, comma or '|', no leading '-'? */
int key_is_one(const char *key);

/* Has S a byte outside ASCII? Only such a key can differ between the two. */
int key_beyond_ascii(const char *s);

/* The shard directory name for an encoded key: the first two bytes when the first
 * is ASCII (the second character whole with AIS_SHARD_CHARS), else the whole FIRST
 * character, 2 to 4 bytes. APFS refuses a filename that is not valid UTF-8, so a
 * truncated one meant the posting could not be written at all on macOS and iOS. OUT
 * needs AIS_PREFIX_MAX bytes. */
int key_prefix(const char *enc, char *out, size_t outsz);

/* The file name a posting takes on THIS platform for an encoded key, and the
 * encoded key back from a file name read out of a shard. POSIX: the identity.
 * Windows: NTFS refuses the six bytes : < > " ? * in a name, and a colon is
 * worse than refused, "due:2020" opens a stream called 2020 of a file called
 * due, which no directory listing shows. Each of the six becomes the
 * private-use character U+F000 + byte (three bytes, EF 80 80+byte), the
 * mapping Cygwin and Samba use, and comes back on read. OUT needs up to three
 * bytes per input byte; a name that would not fit returns -1. The shard
 * prefix is taken from the file name, so it is a legal directory name too. */
int key_fsname(const char *enc, char *out, size_t outsz);
int key_fsdecode(const char *name, char *out, size_t outsz);
/* The Windows mapping itself, on every platform, so the tests can see it. */
int key_fsname_win(const char *enc, char *out, size_t outsz);
int key_fsdecode_win(const char *name, char *out, size_t outsz);

/* One character. key_utf8_cp decodes it (an invalid byte decodes as itself, length
 * 1); key_utf8_put encodes one, up to four bytes, returning the length. key_fold_cp
 * is the small letter of a capital: ASCII, and every Latin, Greek and Cyrillic one
 * whose small letter takes as many bytes; everything else is itself. */
unsigned long key_utf8_cp(const char *s, int *len);
int key_utf8_put(unsigned long c, char *out);
unsigned long key_fold_cp(unsigned long c);

#endif /* AIS_KEY_H */
