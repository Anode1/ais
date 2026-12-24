/* syn.h -- synonyms: tags that a search reads as one (LAYOUT.md, "synonyms").
 *
 * The file is a list of statements: two tags are synonyms, or a tag left its group.
 * A group is every tag connected by pairs that hold. A record keeps the tag it was
 * filed under, so a tag taken out has its old answers back. ais.h has the calls a
 * front end makes. */
#ifndef AIS_SYN_H
#define AIS_SYN_H

#include "ais.h"

/* The tags one group holds; an add past it is refused. A sync can join two groups
 * into a longer one, so a search reads up to AIS_SYN_READ of them. */
#define AIS_SYN_MAX  32
#define AIS_SYN_READ 128

/* One group, its tags folded, end to end in POOL: room for AIS_SYN_MAX of the longest.
 * The first is the tag it was asked for; n is 0 when that is no key. */
typedef struct syn_group {
    int   n, used;
    short at[AIS_SYN_READ];
    char  pool[AIS_SYN_MAX * (AIS_KEY_NAME_MAX + 1)];
} syn_group;
#define syn_key(g, i) ((g)->pool + (g)->at[i])

/* The group of KEY into G, KEY alone when it has no synonym. 0, or -1 on error. */
int syn_of(const ais *a, const char *key, syn_group *g);

/* Is ENC, a folded tag, in G? */
int syn_has(const syn_group *g, const char *enc);

/* State that X and Y are one tag since the time TS, or, with Y "", that X left its
 * group then. Of two such statements the later stays. The caller has the writer lock.
 * 1 written, 0 known already, -1 on error. */
int syn_put(const ais *a, const char *ts, const char *x, const char *y);

/* LINE of another device's file: syn_put with the writer lock taken here. -2 for a
 * line that is no statement. */
int syn_merge(ais *a, const char *line);

/* Every statement of the file as a line, PREFIX in front. */
int syn_export(const ais *a, FILE *out, const char *prefix);

#endif /* AIS_SYN_H */
