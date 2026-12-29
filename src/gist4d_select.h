#ifndef LAPLACE_GIST4D_SELECT_H
#define LAPLACE_GIST4D_SELECT_H
#include "frontier_index_internal.h"

/* The identity array is sorted in place by the frontier. Tiers scatter
 * back to the original positions so a seek never ranks by probe order. */
typedef struct {
    lp_mask entity_required, entity_forbidden;
    PgTierMasks path;
    bool masked, defer, impossible;
    int16 lower, upper;
    Relation paths;
    const char *column;
    PresenceKey *keys;
    int16 *tiers;
    size_t capacity;
    MemoryContext scratch;
} PgTierBatch;

void lp_pg_tier_batch_open(PgTierBatch *batch, int16 lower, int16 upper, int k,
                           const lp_mask256 *required, const lp_mask256 *forbidden);
void lp_pg_tier_batch_close(PgTierBatch *batch);
void lp_pg_tier_batch_match(PgTierBatch *batch, size_t count);

static inline bool lp_pg_needs_entity_mask(const PgTierBatch *batch)
{
    return (batch->entity_required | batch->entity_forbidden) != 0;
}

static inline bool lp_pg_entity_eligible(const PgTierBatch *batch, TupleTableSlot *slot, AttrNumber att)
{
    if (!lp_pg_needs_entity_mask(batch)) return true;
    bool missing;
    Datum value = slot_getattr(slot, att, &missing);
    if (missing) ereport(ERROR, (errmsg("Missing entity mask for form selection")));
    lp_mask mask = lp_pg_entity_mask(value);
    return (mask & batch->entity_required) == batch->entity_required &&
           !(mask & batch->entity_forbidden);
}

typedef struct { lp_id id; int64 hilbert; int16 tier; } HilbertNeighbor;
typedef struct {
    Relation part, idx;
    IndexScanDesc scan;
    TupleTableSlot *slot;
    Buffer vmbuffer;
    AttrNumber a_id, a_hilb, a_mask;
    bool index_only;
} HilbPartHandle;

void lp_pg_hilbert_open(HilbPartHandle *h, Relation part, Relation idx, PgTierBatch *batch);
void lp_pg_hilbert_close(HilbPartHandle *h);
void lp_pg_hilbert_range(int64 lo, int64 hi, bool atoms_only,
                         void (*visit)(const lp_id *, void *), void *context);
bool lp_pg_hilbert_next(HilbPartHandle *h, ScanDirection direction, PgTierBatch *batch,
                         size_t *budget, HilbertNeighbor *out);
bool lp_pg_hilbert_seek(HilbPartHandle *h, Snapshot snap, int64 key, StrategyNumber strategy,
                         const lp_id *exclude, HilbertNeighbor *top, int *count, int k,
                         PgTierBatch *batch, size_t *budget);
#endif
