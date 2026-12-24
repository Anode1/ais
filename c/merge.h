/* merge.h -- k-way streaming merge over sorted posting streams.
 *
 * Generalises the sorted two-pointer set ops (attic/set.c) from in-memory
 * arrays to file heads: each surviving id is emitted once, ascending, and
 * tombstoned ids are suppressed. Memory is one head per stream.
 *
 * A term is one key of the query: one stream, or one for each of its synonyms.
 * AIS_AND = intersection (an id every term holds), AIS_OR = union (any stream).
 */
#ifndef AIS_MERGE_H
#define AIS_MERGE_H

#include "ais.h"
#include "post.h"

/* Run the merge over the NSTREAMS open posting streams in MODE, emitting each
 * surviving (non-tombstoned) id through CB. TERM[i] is the term of stream i, 0 to
 * NTERMS-1, never less than the one before. Suppression is delegated to A
 * (tomb_contains). Returns 0, the callback's stop code, or -1 on error.
 * The streams are consumed (advanced to exhaustion) but not closed. */
int merge_run(ais *a, post_stream *streams, int nstreams, const int *term, int nterms,
              ais_mode mode, ais_id_cb cb, void *ctx);

#endif /* AIS_MERGE_H */
