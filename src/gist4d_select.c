/* Shared tier and mask verification for GiST and ordered Hilbert scans. */
#include "gist4d_select.h"

void lp_pg_tier_batch_open(PgTierBatch *batch, int16 lower, int16 upper, int k,
                           const lp_mask256 *required, const lp_mask256 *forbidden)
{
    *batch = (PgTierBatch){.lower = lower, .upper = upper};
    if (required) batch->path.required = *required;
    if (forbidden) batch->path.forbidden = *forbidden;
    if (lp_mask256_intersects(&batch->path.required, &batch->path.forbidden))
        batch->impossible = true;
    if (batch->path.required.w[0] || batch->path.forbidden.w[0]) {
        const lp_highway *hw = lp_pg_highway();
        lp_mask fields = 0;
        for (size_t i = 0; i < hw->nbanks; i++)
            if (strcmp(hw->bank[i].carrier, "entity") == 0)
                fields |= lp_mask_field(&hw->bank[i]);
        batch->entity_required = batch->path.required.w[0] & fields;
        batch->entity_forbidden = batch->path.forbidden.w[0] & fields;
        batch->path.required.w[0] &= ~fields;
        batch->path.forbidden.w[0] &= ~fields;
    }
    if (lp_mask256_intersects(&batch->path.required, &batch->path.required) ||
        lp_mask256_intersects(&batch->path.forbidden, &batch->path.forbidden))
        batch->masked = true;

    batch->defer = lower <= 0 && upper < 0 && !batch->masked;
    if (!batch->defer && upper != 0) {
        const char *selected[] = {"entity", "tier", "mask"};
        batch->paths = lp_pg_read_parent(lp_pg_relation("physicality"), &batch->column,
                                          selected, batch->masked ? 3 : 2);
    }
    /* One page of keys amortizes selective seeks even for k=1. Never
     * let k dictate an unbounded work buffer or a nomination cutoff. */
    size_t bytes = Min((size_t)work_mem * 1024, (size_t)MaxAllocSize);
    size_t per_key = sizeof(PresenceKey) + sizeof(int16) + sizeof(HilbertNeighbor);
    size_t budget = Max((size_t)1, bytes / per_key);
    batch->capacity = Min(Min(budget, lp_pg_fi_array_ids()), Max((size_t)k, BLCKSZ / sizeof(PresenceKey)));
    batch->keys = palloc_array(PresenceKey, batch->capacity);
    batch->tiers = palloc_array(int16, batch->capacity);
    batch->scratch = AllocSetContextCreate(CurrentMemoryContext, "Native form tier batch", ALLOCSET_SMALL_SIZES);
}

void lp_pg_tier_batch_close(PgTierBatch *batch)
{
    if (batch->paths) table_close(batch->paths, NoLock);
    MemoryContextDelete(batch->scratch);
    pfree(batch->keys);
    pfree(batch->tiers);
}

void lp_pg_tier_batch_match(PgTierBatch *batch, size_t count)
{
    if (!count) return;
    Assert(count <= batch->capacity);
    if (batch->defer) return;
    if (batch->upper == 0) {
        const lp_tier0_record *t0 = lp_pg_tier0();
        for (size_t i = 0; i < count; i++)
            batch->tiers[i] = !batch->masked && lp_tier0_codepoint(t0, &batch->keys[i].id) >= 0 ? 0 : -1;
        return;
    }
    for (size_t i = 0; i < count; i++) {
        batch->keys[i].ordinal = (int64)i + 1;
        batch->tiers[i] = -1;
    }
    MemoryContext previous = MemoryContextSwitchTo(batch->scratch);
    PG_TRY(); {
        lp_pg_fi_match_tiers(batch->paths, batch->column, batch->keys, count, batch->lower,
                             batch->upper, batch->tiers, batch->masked ? &batch->path : NULL);
    } PG_FINALLY(); {
        MemoryContextSwitchTo(previous);
        MemoryContextReset(batch->scratch);
    } PG_END_TRY();
}
