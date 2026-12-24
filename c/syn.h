/* syn.h -- synonyms: tags that a search reads as one (LAYOUT.md, "synonyms").
 *
 * The file is a list of statements: a tag is in a group, it left it, two groups are
 * one. A record keeps the tag it was filed under, so a tag taken out has its old answers
 * back. ais.h has the calls a front end makes. */
#ifndef AIS_SYN_H
#define AIS_SYN_H

#include "ais.h"

/* The tags one group holds; an add past it is refused. A sync or a rename can join two
 * groups into a longer one, so a search reads up to AIS_SYN_READ. */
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

/* ais_synonym_add for groups of MAX tags together, a due:DATE key too: a rename. */
int syn_join(ais *a, const char *key, const char *other, int max);

/* Add LINE of another device's file: 1, 0 when it is there, -1 on error, -2 when it is
 * no statement. */
int syn_merge(ais *a, const char *line);

/* Every statement of the file as a line, PREFIX in front. 0, or -1 on error. */
int syn_export(const ais *a, FILE *out, const char *prefix);

#endif /* AIS_SYN_H */
