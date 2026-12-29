/* Rooted Glicko-2 series evaluation, consensus partition writes, and stage
 * accumulation (laplace_series_snapshot, laplace_attest_stage,
 * laplace_attest_series, laplace_accumulate_series). */
#include "attribution_internal.h"

static int pg_series_by_claim(const void *a, const void *b)
{
    return memcmp(((const PgSeriesObservation *)a)->claim.b, ((const PgSeriesObservation *)b)->claim.b, sizeof(lp_id));
}

static void record_series_observation(PgSeriesBatch *batch, const lp_id *claim, const lp_id *witness,
                                      bool has_lin, const lp_id *lineage, int64 games, double score, double trust)
{
    if (games <= 0 || games > INT64CONST(9007199254740992)) lp_pg_attr_series_invalid();
    if (!isfinite(score) || score < 0.0 || score > 1.0 || !isfinite(trust) || trust < -1.0 || trust > 1.0)
        lp_pg_attr_series_invalid();
    PgSeriesObservation o = {
        .claim = *claim,
        .witness = *witness,
        .games = (uint64_t)games,
        .score = score,
        .trust = trust,
        .has_lineage = has_lin ? 1 : 0
    };
    if (has_lin) o.lineage = *lineage;

    uint8_t key[49] = {0};
    memcpy(key, o.claim.b, 16);
    memcpy(key + 16, o.witness.b, 16);
    memcpy(key + 32, o.lineage.b, 16);
    key[48] = o.has_lineage;
    bool fresh = false;
    lp_strmap_put(batch->pending, key, sizeof key, &fresh);
    if (!fresh) lp_pg_attr_series_invalid();
    lp_strmap_put(batch->pairs, key, 32, NULL);
    double *prev_trust = lp_strmap_get(batch->trusts, key + 16, 33, &fresh);
    if (!fresh && *prev_trust != o.trust) lp_pg_attr_series_invalid();
    *prev_trust = o.trust;
    lp_push(&batch->observations, o);
}

void lp_pg_attr_collect_stage_claims_masked(Oid relid, Oid native_id, uint16_t bucket_mask, uint16_t sub_mask,
                                            lp_idmap *claims, uint16_t *buckets_out)
{
    Relation rel = table_open(relid, AccessShareLock);
    AttrNumber ac = lp_pg_attr_require_attnum(relid, "claim", native_id, NULL);
    Snapshot snap = GetActiveSnapshot();
    TableScanDesc scan = table_beginscan(rel, snap, 0, NULL);
    TupleTableSlot *slot = table_slot_create(rel, NULL);
    while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
        CHECK_FOR_INTERRUPTS();
        bool missing = false;
        Datum val = slot_getattr(slot, ac, &missing);
        if (missing) lp_pg_attr_series_invalid();
        lp_id claim;
        memcpy(claim.b, DatumGetPointer(val), sizeof(lp_id));
        uint16_t bit = (uint16_t)(1u << (claim.b[0] >> 4));
        if (!(bucket_mask & bit)) { ExecClearTuple(slot); continue; }
        if (sub_mask != 0xFFFFu && !((sub_mask >> (claim.b[0] & 0x0Fu)) & 1u)) { ExecClearTuple(slot); continue; }
        lp_idmap_put(claims, &claim, NULL);
        if (buckets_out) *buckets_out |= bit;
        ExecClearTuple(slot);
    }
    ExecDropSingleTupleTableSlot(slot);
    table_endscan(scan);
    table_close(rel, NoLock);
}

void lp_pg_attr_collect_stage_claims(Oid relid, Oid native_id, lp_idmap *claims, uint16_t *buckets_out)
{
    lp_pg_attr_collect_stage_claims_masked(relid, native_id, 0xFFFFu, 0xFFFFu, claims, buckets_out);
}

static void scan_pending_for_claims(Oid pending_oid, Oid native_id, PgSeriesBatch *batch)
{
    Relation pending = table_open(pending_oid, AccessShareLock);
    AttrNumber ac = lp_pg_attr_require_attnum(pending_oid, "claim", native_id, NULL);
    AttrNumber aw = lp_pg_attr_require_attnum(pending_oid, "witness", native_id, NULL);
    AttrNumber al = lp_pg_attr_require_attnum(pending_oid, "lineage", native_id, NULL);
    AttrNumber ag = lp_pg_attr_require_attnum(pending_oid, "games", InvalidOid, NULL);
    AttrNumber asc = lp_pg_attr_require_attnum(pending_oid, "score", InvalidOid, NULL);
    AttrNumber at = lp_pg_attr_require_attnum(pending_oid, "trust", InvalidOid, NULL);
    Oid tg = get_atttype(pending_oid, ag);
    Oid tsc = get_atttype(pending_oid, asc);
    Oid tt = get_atttype(pending_oid, at);

    Snapshot snap = GetActiveSnapshot();
    size_t count = lp_idmap_count(batch->claims);
    Oid idxOid = (count <= 4096) ? lp_pg_attr_find_claim_btree_index(pending, ac) : InvalidOid;
    TupleTableSlot *slot = table_slot_create(pending, NULL);

    if (OidIsValid(idxOid)) {
        Relation idx = index_open(idxOid, AccessShareLock);
        Oid eq_op = get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
        RegProcedure eq_proc = get_opcode(eq_op);
        lp_id *uniq = palloc(sizeof(lp_id) * count);
        memcpy(uniq, lp_idmap_keys(batch->claims), sizeof(lp_id) * count);
        lp_sort(uniq, count, sizeof(lp_id), lp_id_cmp);

        IndexScanDesc iscan = index_beginscan(pending, idx, snap, NULL, 1, 0);
        size_t window = frontier_window_ids();
        for (size_t off = 0; off < count;) {
            size_t take = Min(window, count - off);
            ArrayType *arr = id_array_of(native_id, uniq + off, (int)take);
            ScanKeyData sk;
            ScanKeyEntryInitialize(&sk, SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                                   idx->rd_indcollation[0], eq_proc, PointerGetDatum(arr));
            index_rescan(iscan, &sk, 1, NULL, 0);
            while (index_getnext_slot(iscan, ForwardScanDirection, slot)) {
                CHECK_FOR_INTERRUPTS();
                bool mc, mw, ml, mg, msc, mt;
                Datum vc = slot_getattr(slot, ac, &mc);
                if (!mc) {
                    lp_id claim, witness, lineage = {0};
                    memcpy(claim.b, DatumGetPointer(vc), 16);
                    Datum vw = slot_getattr(slot, aw, &mw);
                    if (mw) lp_pg_attr_series_invalid();
                    memcpy(witness.b, DatumGetPointer(vw), 16);
                    Datum vl = slot_getattr(slot, al, &ml);
                    if (!ml) memcpy(lineage.b, DatumGetPointer(vl), 16);
                    int64 games = lp_pg_attr_read_int64_slot(slot, ag, tg, &mg); if (mg) lp_pg_attr_series_invalid();
                    double score = lp_pg_attr_read_float8_slot(slot, asc, tsc, &msc); if (msc) lp_pg_attr_series_invalid();
                    double trust = lp_pg_attr_read_float8_slot(slot, at, tt, &mt); if (mt) lp_pg_attr_series_invalid();
                    record_series_observation(batch, &claim, &witness, !ml, &lineage, games, score, trust);
                }
                ExecClearTuple(slot);
            }
            pfree(arr);
            off += take;
        }
        index_endscan(iscan);
        index_close(idx, NoLock);
        pfree(uniq);
    } else {
        TableScanDesc tscan = table_beginscan(pending, snap, 0, NULL);
        while (table_scan_getnextslot(tscan, ForwardScanDirection, slot)) {
            CHECK_FOR_INTERRUPTS();
            bool mc, mw, ml, mg, msc, mt;
            Datum vc = slot_getattr(slot, ac, &mc);
            if (!mc) {
                lp_id claim;
                memcpy(claim.b, DatumGetPointer(vc), 16);
                if (lp_idmap_find(batch->claims, &claim) >= 0) {
                    lp_id witness, lineage = {0};
                    Datum vw = slot_getattr(slot, aw, &mw);
                    if (mw) lp_pg_attr_series_invalid();
                    memcpy(witness.b, DatumGetPointer(vw), 16);
                    Datum vl = slot_getattr(slot, al, &ml);
                    if (!ml) memcpy(lineage.b, DatumGetPointer(vl), 16);
                    int64 games = lp_pg_attr_read_int64_slot(slot, ag, tg, &mg); if (mg) lp_pg_attr_series_invalid();
                    double score = lp_pg_attr_read_float8_slot(slot, asc, tsc, &msc); if (msc) lp_pg_attr_series_invalid();
                    double trust = lp_pg_attr_read_float8_slot(slot, at, tt, &mt); if (mt) lp_pg_attr_series_invalid();
                    record_series_observation(batch, &claim, &witness, !ml, &lineage, games, score, trust);
                }
            }
            ExecClearTuple(slot);
        }
        table_endscan(tscan);
    }

    ExecDropSingleTupleTableSlot(slot);
    table_close(pending, NoLock);
}

typedef struct {
    PgClaimBinding binding;
    lp_idmap *front;
    size_t found;
    PgRivalryEvalMode rmode;
    const PgRoutes *routes;
    const lp_highway *hw;
    MemoryContext caller_ctx;
    lp_idmap *claim_slots;
    lp_strmap *touched_slots;
    lp_idmap *touched_subjs;
    lp_idmap *touched_pair_probes;
} VerifySlotCtx;

static void verify_and_slot_row(const lp_id *id, Datum path, Datum mask, void *context)
{
    VerifySlotCtx *ctx = (VerifySlotCtx *)context;
    if (!id || !path || !mask) return;
    if ((lp_pg_phys_mask_w0(mask) & ctx->binding.claim) == 0) return;

    MemoryContext prev = MemoryContextSwitchTo(ctx->binding.context);
    ScopedGeo g = geo_of(path);
    lp_claim_parts parts;
    bool ok = lp_claim_decode(g.p, &parts);
    if (ok && parts.arity == 3 && parts.has_relation) {
        size_t total = 0;
        for (size_t i = 0; i < g.p.n; i++) {
            uint32_t run = lp_path_run(g.p, i);
            if (run > (uint32_t)(PG_INT64_MAX - (int64)total))
                ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
                                errmsg("laplace_path_length: run count exceeds bigint")));
            total += run;
        }
    }
    geo_free(&g);
    MemoryContextSwitchTo(prev);
    MemoryContextReset(ctx->binding.context);
    if (!ok) return;

    if (ctx->front) {
        bool fresh = false;
        lp_idmap_put(ctx->front, id, &fresh);
        if (!fresh) return;
    }
    ctx->found++;

    if (ctx->rmode != PG_RIVALRY_ISOLATED && ctx->claim_slots) {
        int32 smode = LP_RIVALRY_NONE;
        uint32 sside = 0;
        uint8_t skey[33];
        lp_id probe_id = {{0}};
        int16 probe_ep = 1;
        if (lp_pg_rivalry_slot_classify(ctx->routes, ctx->hw, &parts, &smode, skey, &sside,
                                        &probe_id, &probe_ep)) {
            MemoryContext old = MemoryContextSwitchTo(ctx->caller_ctx);
            PgClaimSlotInfo *si = lp_idmap_get(ctx->claim_slots, id, NULL);
            si->mode = smode;
            si->side = sside;
            memcpy(si->key, skey, sizeof skey);
            if (ctx->rmode == PG_RIVALRY_EXPAND) {
                lp_strmap_put(ctx->touched_slots, si->key, sizeof si->key, NULL);
                if (probe_ep == 3 && ctx->touched_pair_probes)
                    lp_idmap_put(ctx->touched_pair_probes, &probe_id, NULL);
                else
                    lp_idmap_put(ctx->touched_subjs, &probe_id, NULL);
            }
            MemoryContextSwitchTo(old);
        }
    }
}

typedef struct {
    const PgRoutes *routes;
    const lp_highway *hw;
    lp_strmap *touched_slots;
    lp_idmap *claims;
    lp_idmap *claim_slots;
    MemoryContext row_ctx;
    MemoryContext caller_ctx;
} ExpandSiblingCtx;

static void expand_sibling_visit(const PgHolderHit *hit, void *context)
{
    ExpandSiblingCtx *ctx = (ExpandSiblingCtx *)context;
    if (!hit || hit->hub || !hit->path) return;
    MemoryContext prev = MemoryContextSwitchTo(ctx->row_ctx);
    ScopedGeo g = geo_of(hit->path);
    lp_claim_parts parts;
    bool ok = lp_claim_decode(g.p, &parts);
    geo_free(&g);
    MemoryContextSwitchTo(prev);
    MemoryContextReset(ctx->row_ctx);
    if (!ok) return;

    int32 smode = LP_RIVALRY_NONE;
    uint32 sside = 0;
    uint8_t skey[33];
    if (!lp_pg_rivalry_slot_classify(ctx->routes, ctx->hw, &parts, &smode, skey, &sside, NULL, NULL))
        return;
    if (lp_strmap_find(ctx->touched_slots, skey, sizeof skey) < 0) return;

    MemoryContext old = MemoryContextSwitchTo(ctx->caller_ctx);
    lp_idmap_put(ctx->claims, &hit->entity, NULL);
    PgClaimSlotInfo *si = lp_idmap_get(ctx->claim_slots, &hit->entity, NULL);
    si->mode = smode;
    si->side = sside;
    memcpy(si->key, skey, sizeof skey);
    MemoryContextSwitchTo(old);
}

/* Group the client-computed claim set once, classify rivalry slots via
 * laplace.routes + tier0.highway, and optionally expand touched rivalry slots
 * via GIN to include all existing sibling claims. */
void lp_pg_attr_prepare_rivalry_slots(lp_idmap *claims, lp_idmap *tiers, bool verify,
                                      PgRivalryEvalMode rmode, lp_idmap *out_claim_slots)
{
    size_t count = lp_idmap_count(claims);
    if (!count) return;

    PgRoutes *routes = (rmode != PG_RIVALRY_ISOLATED) ? lp_pg_routes_optional() : NULL;
    const lp_highway *hw = (rmode != PG_RIVALRY_ISOLATED) ? lp_pg_highway() : NULL;
    VerifySlotCtx vctx = {
        .rmode = rmode,
        .routes = routes,
        .hw = hw,
        .caller_ctx = CurrentMemoryContext,
        .claim_slots = out_claim_slots,
        .touched_slots = (rmode == PG_RIVALRY_EXPAND) ? lp_strmap_sized(1) : NULL,
        .touched_subjs = (rmode == PG_RIVALRY_EXPAND) ? lp_idmap_new() : NULL,
        .touched_pair_probes = (rmode == PG_RIVALRY_EXPAND) ? lp_idmap_new() : NULL
    };
    lp_pg_claim_bind(&vctx.binding);

    PG_TRY(); {
        const lp_id *ids = lp_idmap_keys(claims);
        if (!tiers) {
            lp_pg_lookup_paths(ids, count, true, verify_and_slot_row, &vctx);
        } else {
            size_t sizes[256] = {0}, starts[256], next[256], offset = 0;
            uint8 *levels = palloc(count);
            lp_id *ordered = palloc_extended(count * sizeof(*ordered), MCXT_ALLOC_HUGE);
            for (size_t i = 0; i < count; i++) {
                const uint8 *tier = claims == tiers ? lp_idmap_at(tiers, i) : lp_idmap_lookup(tiers, ids + i);
                levels[i] = tier ? *tier : 0;
                sizes[levels[i]]++;
            }
            for (int level = 0; level < 256; level++) {
                starts[level] = next[level] = offset;
                offset += sizes[level];
            }
            for (size_t i = 0; i < count; i++) ordered[next[levels[i]]++] = ids[i];
            vctx.front = lp_idmap_new();
            for (int level = 1; level < 256; level++) {
                if (sizes[level])
                    lp_pg_lookup_paths_tiers(ordered + starts[level], sizes[level], true, level, level,
                                             verify_and_slot_row, &vctx);
            }
            size_t misses = sizes[0];
            if (lp_idmap_count(vctx.front) != count - sizes[0]) {
                for (size_t i = sizes[0]; i < count; i++)
                    if (lp_idmap_find(vctx.front, ordered + i) < 0) ordered[misses++] = ordered[i];
                if (verify)
                    ereport(WARNING, (errmsg("claim verification: %llu tier misses require cross-partition lookup",
                                            (unsigned long long)(misses - sizes[0]))));
            }
            if (misses) lp_pg_lookup_paths(ordered, misses, true, verify_and_slot_row, &vctx);
            size_t distinct = lp_idmap_count(vctx.front);
            lp_idmap_free(vctx.front);
            vctx.front = NULL;
            pfree(ordered);
            pfree(levels);
            if (verify && distinct != count) lp_pg_attr_series_invalid();
        }
        if (verify && vctx.found != count) lp_pg_attr_series_invalid();

        if (rmode == PG_RIVALRY_EXPAND && vctx.touched_slots && lp_strmap_count(vctx.touched_slots) > 0) {
            ExpandSiblingCtx ectx = {
                .routes = routes,
                .hw = hw,
                .touched_slots = vctx.touched_slots,
                .claims = claims,
                .claim_slots = out_claim_slots,
                .row_ctx = vctx.binding.context,
                .caller_ctx = CurrentMemoryContext
            };
            const size_t win = 4096u;
            if (vctx.touched_subjs && lp_idmap_count(vctx.touched_subjs) > 0) {
                size_t nsubjs = lp_idmap_count(vctx.touched_subjs);
                const lp_id *subjs = lp_idmap_keys(vctx.touched_subjs);
                for (size_t off = 0; off < nsubjs; off += win) {
                    CHECK_FOR_INTERRUPTS();
                    int take = (int)Min(win, nsubjs - off);
                    lp_pg_holders_direct(subjs + off, take, NULL, 0, false, -1, -1, 1,
                                         vctx.binding.claim, 1, expand_sibling_visit, &ectx);
                }
            }
            if (vctx.touched_pair_probes && lp_idmap_count(vctx.touched_pair_probes) > 0) {
                size_t npairs = lp_idmap_count(vctx.touched_pair_probes);
                const lp_id *pprobes = lp_idmap_keys(vctx.touched_pair_probes);
                for (size_t off = 0; off < npairs; off += win) {
                    CHECK_FOR_INTERRUPTS();
                    int take = (int)Min(win, npairs - off);
                    lp_pg_holders_direct(pprobes + off, take, NULL, 0, false, -1, -1, 1,
                                         vctx.binding.claim, 3, expand_sibling_visit, &ectx);
                }
            }
        }
    } PG_FINALLY(); {
        if (vctx.front) lp_idmap_free(vctx.front);
        if (vctx.touched_slots) lp_strmap_free(vctx.touched_slots);
        if (vctx.touched_subjs) lp_idmap_free(vctx.touched_subjs);
        if (vctx.touched_pair_probes) lp_idmap_free(vctx.touched_pair_probes);
        MemoryContextDelete(vctx.binding.context);
        lp_pg_routes_free(routes);
    } PG_END_TRY();
}

typedef struct {
    uint8_t key[33];
    int32 mode;
    uint32 side;
    size_t claim_idx;
} SlotMemberRef;

/* Describe whole rivalry groups without expanding or publishing them.
 * Return one row per distinct verified input. A NULL key is an isolated
 * claim, never a shared slot. Use the same key bytes as publication. */
PG_FUNCTION_INFO_V1(laplace_rivalry_slots);
Datum laplace_rivalry_slots(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *result = set_begin(fcinfo,"laplace_rivalry_slots",&td);
    int n = 0;
    lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0),&n);
    lp_idmap *claims = lp_idmap_new();
    lp_idmap *slots = lp_idmap_sized(sizeof(PgClaimSlotInfo));
    PG_TRY(); {
        for (int i=0; i<n; i++) lp_idmap_put(claims,ids+i,NULL);
        lp_pg_attr_prepare_rivalry_slots(claims,NULL,true,PG_RIVALRY_GROUP_ONLY,slots);
        for (size_t i=0; i<lp_idmap_count(claims); i++) {
            CHECK_FOR_INTERRUPTS();
            const lp_id *id=lp_idmap_key(claims,i);
            const PgClaimSlotInfo *slot=lp_idmap_lookup(slots,id);
            Datum v[]={PointerGetDatum(id),0,0};
            bool missing[]={false,!slot,!slot};
            if (slot) {
                v[1]=PointerGetDatum(bytes_datum(slot->key,sizeof slot->key));
                v[2]=Int32GetDatum((int32)slot->side);
            }
            set_put(fcinfo,result,td,v,missing);
            if (slot) pfree(DatumGetPointer(v[1]));
        }
    } PG_FINALLY(); {
        lp_idmap_free(slots);
        lp_idmap_free(claims);
        pfree(ids);
    } PG_END_TRY();
    PG_RETURN_NULL();
}

static int slot_member_cmp(const void *a, const void *b)
{
    const SlotMemberRef *x = (const SlotMemberRef *)a;
    const SlotMemberRef *y = (const SlotMemberRef *)b;
    int c = memcmp(x->key, y->key, sizeof x->key);
    if (c) return c;
    return x->claim_idx < y->claim_idx ? -1 : (x->claim_idx > y->claim_idx ? 1 : 0);
}

void lp_pg_attr_solve_rivalry_groups(const lp_id *ordered_claims, size_t nclaims,
                                     const size_t *entry_offs, const lp_series_entry *all_entries, size_t nentries,
                                     lp_idmap *claim_slots, lp_standing *standings_out, bool *present_out,
                                     lp_series_information **info_out, size_t **info_offs_out,
                                     MemoryContext alloc_ctx)
{
    if (!nclaims) return;
    bool want_info = (info_out != NULL && info_offs_out != NULL);
    lp_series_information *all_info = NULL;
    size_t *claim_info_first = NULL;
    size_t *claim_info_len = NULL;
    size_t all_info_at = 0;
    if (want_info) {
        all_info = MemoryContextAllocZero(alloc_ctx, (nentries ? nentries : 1) * sizeof(*all_info));
        claim_info_first = palloc0(nclaims * sizeof(*claim_info_first));
        claim_info_len = palloc0(nclaims * sizeof(*claim_info_len));
    }

    uint8_t *handled = palloc0(nclaims);
    lp_vec(SlotMemberRef) slotted = {0};
    if (claim_slots && lp_idmap_count(claim_slots) > 0) {
        for (size_t i = 0; i < nclaims; i++) {
            const PgClaimSlotInfo *si = lp_idmap_lookup(claim_slots, &ordered_claims[i]);
            if (si && si->mode != LP_RIVALRY_NONE) {
                SlotMemberRef ref = { .mode = si->mode, .side = si->side, .claim_idx = i };
                memcpy(ref.key, si->key, sizeof ref.key);
                lp_push(&slotted, ref);
            }
        }
    }

    lp_rating prior = lp_rating_stock();
    if (slotted.n >= 2) {
        lp_sort(slotted.v, slotted.n, sizeof(*slotted.v), slot_member_cmp);
        for (size_t s = 0; s < slotted.n;) {
            CHECK_FOR_INTERRUPTS();
            size_t e = s + 1;
            while (e < slotted.n && memcmp(slotted.v[s].key, slotted.v[e].key, 33) == 0) e++;
            size_t m = e - s;
            if (m >= 2) {
                lp_rivalry_claim *rc = palloc(m * sizeof(*rc));
                lp_standing *rst = palloc0(m * sizeof(*rst));
                size_t total_slot_entries = 0;
                for (size_t k = 0; k < m; k++) {
                    size_t ci = slotted.v[s + k].claim_idx;
                    handled[ci] = 1;
                    size_t cnt = entry_offs[ci + 1] - entry_offs[ci];
                    rc[k] = (lp_rivalry_claim){
                        .claim = ordered_claims[ci],
                        .first = entry_offs[ci],
                        .count = cnt,
                        .side = slotted.v[s + k].side
                    };
                    total_slot_entries += cnt;
                }
                size_t *roffs = want_info ? palloc0((m + 1) * sizeof(*roffs)) : NULL;
                lp_series_information *rinfo = (want_info && total_slot_entries)
                    ? palloc(total_slot_entries * sizeof(*rinfo)) : NULL;
                /* Publication and forget request standings only. A nonzero
                 * information capacity advertises a writable output buffer. */
                if (!lp_series_rivalry(&prior, slotted.v[s].mode, rc, m, all_entries, nentries,
                                       rst, rinfo, rinfo ? total_slot_entries : 0, roffs)) {
                    int saved_errno = errno;
                    ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
                                    errmsg("laplace_series: invalid or non-convergent slot rivalry"),
                                    errdetail("errno=%d mode=%d claims=%zu entries=%zu",
                                              saved_errno, (int)slotted.v[s].mode, m, total_slot_entries)));
                }
                for (size_t k = 0; k < m; k++) {
                    size_t ci = slotted.v[s + k].claim_idx;
                    size_t cnt = entry_offs[ci + 1] - entry_offs[ci];
                    if (rst[k].matches > PG_INT64_MAX)
                        ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
                                        errmsg("laplace_series: match count exceeds bigint")));
                    if (cnt > 0) {
                        standings_out[ci] = rst[k];
                        if (present_out) present_out[ci] = true;
                    }
                    if (want_info) {
                        size_t ilen = roffs[k + 1] - roffs[k];
                        claim_info_first[ci] = all_info_at;
                        claim_info_len[ci] = ilen;
                        if (ilen > 0 && rinfo)
                            memcpy(all_info + all_info_at, rinfo + roffs[k], ilen * sizeof(*all_info));
                        all_info_at += ilen;
                    }
                }
                if (rinfo) pfree(rinfo);
                if (roffs) pfree(roffs);
                pfree(rst);
                pfree(rc);
            }
            s = e;
        }
    }
    lp_vec_free(&slotted);

    for (size_t i = 0; i < nclaims; i++) {
        if (handled[i]) continue;
        CHECK_FOR_INTERRUPTS();
        size_t first = entry_offs[i];
        size_t cnt = entry_offs[i + 1] - first;
        if (!cnt) continue;
        lp_standing standing = {0};
        size_t written = 0;
        bool ok = want_info
            ? lp_series_evaluate(&prior, all_entries + first, cnt, &standing,
                                 all_info + all_info_at, cnt, &written)
            : lp_series(all_entries + first, cnt, &standing);
        if (!ok || standing.matches > PG_INT64_MAX) {
            int saved_errno = errno;
            const lp_series_entry *e0 = all_entries + first;
            ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
                            errmsg("laplace_series: invalid or non-convergent rooted series"),
                            errdetail("errno=%d entries=%zu matches=%llu e0=(games=%llu wins=%.17g trust=%.17g wdev=%.17g opp=%.17g/%.17g)",
                                      saved_errno, cnt, (unsigned long long)standing.matches,
                                      (unsigned long long)e0->games, e0->wins, e0->trust,
                                      e0->witness_deviation, e0->opponent.rating, e0->opponent.deviation)));
        }
        standings_out[i] = standing;
        if (present_out) present_out[i] = true;
        if (want_info) {
            claim_info_first[i] = all_info_at;
            claim_info_len[i] = written;
            all_info_at += written;
        }
    }
    pfree(handled);

    if (want_info) {
        lp_series_information *packed = MemoryContextAllocZero(alloc_ctx, (all_info_at ? all_info_at : 1) * sizeof(*packed));
        size_t *offs = MemoryContextAllocZero(alloc_ctx, (nclaims + 1) * sizeof(*offs));
        size_t cur = 0;
        for (size_t i = 0; i < nclaims; i++) {
            offs[i] = cur;
            size_t len = claim_info_len[i];
            if (len > 0)
                memcpy(packed + cur, all_info + claim_info_first[i], len * sizeof(*packed));
            cur += len;
        }
        offs[nclaims] = cur;
        pfree(claim_info_len);
        pfree(claim_info_first);
        pfree(all_info);
        *info_out = packed;
        *info_offs_out = offs;
    }
}

static void release_series(void *data)
{
    PgSeriesBatch *batch=data;
    /* evaluate_series borrows the caller's map even on ERROR. */
    batch->claims=NULL;
    lp_pg_attr_series_batch_free(data);
}

static void evaluate_series(Oid pending_oid, Oid native_id, lp_idmap *claims, lp_idmap *tiers,
                               PgRivalryEvalMode rmode, bool keep_only_requested,
                               MemoryContext result_ctx, PgEvaluatedSeries *out, lp_idmap *prepared)
{
    memset(out, 0, sizeof *out);
    size_t req_count = lp_idmap_count(claims);
    if (!req_count) return;

    MemoryContext caller = CurrentMemoryContext;
    MemoryContext context = AllocSetContextCreate(caller, "Native series batch", ALLOCSET_DEFAULT_SIZES);
    MemoryContextSwitchTo(context);
    PgSeriesBatch *batch = palloc0(sizeof *batch);
    MemoryContextCallback *cleanup = palloc(sizeof *cleanup);
    *cleanup = (MemoryContextCallback){ .func = release_series, .arg = batch };
    MemoryContextRegisterResetCallback(context, cleanup);

    lp_idmap *req_only = NULL;
    if (keep_only_requested && rmode == PG_RIVALRY_EXPAND) {
        req_only = lp_idmap_new();
        const lp_id *rkeys = lp_idmap_keys(claims);
        for (size_t i = 0; i < req_count; i++) lp_idmap_put(req_only, &rkeys[i], NULL);
    }

    lp_idmap *claim_slots = prepared;
    if (!prepared) {
        if (rmode != PG_RIVALRY_ISOLATED) claim_slots=lp_idmap_sized(sizeof(PgClaimSlotInfo));
        lp_pg_attr_prepare_rivalry_slots(claims,tiers,true,rmode,claim_slots);
    }
    size_t count = lp_idmap_count(claims);

    batch->claims = claims;
    batch->witnesses = lp_idmap_sized(sizeof(PgSeriesWitness));
    batch->pending = lp_strmap_sized(1);
    batch->pairs = lp_strmap_sized(1);
    batch->trusts = lp_strmap_sized(sizeof(double));

    if (OidIsValid(pending_oid))
        scan_pending_for_claims(pending_oid, native_id, batch);

    for (size_t i = 0; i < batch->observations.n; i++) {
        const PgSeriesObservation *o = batch->observations.v + i;
        bool fresh;
        PgSeriesWitness *w = lp_idmap_get(batch->witnesses, &o->witness, &fresh);
        if (fresh || !o->has_lineage) {
            w->trust = o->trust;
            w->has_lineage = o->has_lineage;
            if (o->has_lineage) w->lineage = o->lineage;
        }
    }

    lp_pg_read_attestation_rows(lp_idmap_keys(batch->claims), (int)count, NULL, &batch->historical, batch->witnesses);
    lp_pg_attr_ancestors(batch);

    for (size_t i = 0; i < batch->historical.n; i++) {
        const PgAttrRow *r = batch->historical.v + i;
        if (r->games <= 0) continue;
        PgSeriesWitness *w = lp_idmap_lookup(batch->witnesses, &r->trunk);
        if (!w || r->games > 9007199254740992.0 || !isfinite(r->games)) lp_pg_attr_series_invalid();
        uint8_t key[49];
        lp_pg_attr_cwl_key_pack(key, &r->claim, &r->trunk, r->has_dependence, &r->dependence);
        if (lp_strmap_find(batch->pending, key, sizeof key) >= 0) continue;
        if (!r->has_dependence && w->has_lineage) {
            lp_pg_attr_cwl_key_pack(key, &r->claim, &r->trunk, true, &w->lineage);
            if (lp_strmap_find(batch->pending, key, sizeof key) >= 0) continue;
        } else if (r->has_dependence && w->has_lineage && lp_id_eq(&r->dependence, &w->lineage)) {
            lp_pg_attr_cwl_key_pack(key, &r->claim, &r->trunk, false, NULL);
            if (lp_strmap_find(batch->pending, key, sizeof key) >= 0) continue;
        }
        PgSeriesObservation o = {
            .claim = r->claim,
            .witness = r->trunk,
            .games = (uint64_t)r->games,
            .score = r->score / r->games,
            .trust = r->has_dependence ? r->trust : w->trust,
            .has_lineage = r->has_dependence || w->has_lineage,
            .lineage = r->has_dependence ? r->dependence : w->lineage
        };
        lp_push(&batch->observations, o);
    }

    lp_sort(batch->observations.v, batch->observations.n, sizeof(PgSeriesObservation), pg_series_by_claim);

    lp_id *ordered = palloc_extended(count * sizeof(lp_id), MCXT_ALLOC_HUGE);
    lp_standing *standings = palloc_extended(count * sizeof(lp_standing), MCXT_ALLOC_HUGE | MCXT_ALLOC_ZERO);
    bool *present = palloc_extended(count * sizeof(bool), MCXT_ALLOC_HUGE | MCXT_ALLOC_ZERO);
    size_t *entry_offs = palloc_extended((count + 1) * sizeof(size_t), MCXT_ALLOC_HUGE);
    memcpy(ordered, lp_idmap_keys(batch->claims), count * sizeof(lp_id));
    lp_sort(ordered, count, sizeof(lp_id), lp_id_cmp);

    batch->entries.n = 0;
    size_t at = 0;
    for (size_t i = 0; i < count; i++) {
        CHECK_FOR_INTERRUPTS();
        entry_offs[i] = batch->entries.n;
        while (at < batch->observations.n && lp_id_eq(&batch->observations.v[at].claim, ordered + i)) {
            const PgSeriesObservation *o = batch->observations.v + at++;
            lp_id root = lp_pg_attr_series_root(batch, o->has_lineage ? o->lineage : o->witness);
            double wins = fmin((double)o->games, fmax(0.0, (double)o->games * o->score));
            lp_series_entry entry;
            if (!lp_series_attested(root, (double)o->games, wins, o->trust, &entry))
                lp_pg_attr_series_invalid();
            lp_push(&batch->entries, entry);
        }
    }
    entry_offs[count] = batch->entries.n;

    lp_pg_attr_solve_rivalry_groups(ordered, count, entry_offs, batch->entries.v, batch->entries.n,
                                    claim_slots, standings, present, NULL, NULL, context);

    size_t out_n = req_only ? req_count : count;
    lp_id *out_claims = MemoryContextAlloc(result_ctx, (out_n ? out_n : 1) * sizeof(lp_id));
    lp_standing *out_standings = MemoryContextAllocZero(result_ctx, (out_n ? out_n : 1) * sizeof(lp_standing));
    bool *out_present = MemoryContextAllocZero(result_ctx, (out_n ? out_n : 1) * sizeof(bool));
    size_t dst = 0;
    for (size_t i = 0; i < count; i++) {
        if (req_only && lp_idmap_find(req_only, &ordered[i]) < 0) continue;
        out_claims[dst] = ordered[i];
        out_standings[dst] = standings[i];
        out_present[dst] = present[i];
        dst++;
    }

    if (claim_slots && !prepared) lp_idmap_free(claim_slots);
    if (req_only) lp_idmap_free(req_only);
    MemoryContextSwitchTo(caller);
    MemoryContextDelete(context);

    out->claims = out_claims;
    out->standings = out_standings;
    out->present = out_present;
    out->count = dst;
}

void lp_pg_attr_eval_series_ex(Oid pending_oid, Oid native_id, lp_idmap *claims, lp_idmap *tiers,
                               PgRivalryEvalMode rmode, bool keep_only_requested,
                               MemoryContext result_ctx, PgEvaluatedSeries *out)
{
    evaluate_series(pending_oid,native_id,claims,tiers,rmode,keep_only_requested,result_ctx,out,NULL);
}

void lp_pg_attr_eval_series_for_claims(Oid pending_oid, Oid native_id, lp_idmap *claims,
                                       MemoryContext result_ctx, PgEvaluatedSeries *out)
{
    lp_pg_attr_eval_series_ex(pending_oid, native_id, claims, NULL, PG_RIVALRY_EXPAND, true, result_ctx, out);
}

PG_FUNCTION_INFO_V1(laplace_series_snapshot);
Datum laplace_series_snapshot(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *result = set_begin(fcinfo, "laplace_series_snapshot", &td);
    if (PG_ARGISNULL(0)) lp_pg_attr_series_invalid();

    Oid physicality = lp_pg_relation("physicality");
    Oid native_id = get_atttype(physicality, get_attnum(physicality, "entity"));
    Oid pending = lp_pg_attr_series_stage(PG_GETARG_OID(0), "claim", native_id, false);
    Oid changed = InvalidOid;
    bool stage_selection = get_fn_expr_argtype(fcinfo->flinfo, 1) == REGCLASSOID;
    if (stage_selection && PG_ARGISNULL(1)) lp_pg_attr_series_invalid();
    if (stage_selection) changed = lp_pg_attr_series_stage(PG_GETARG_OID(1), "claim", native_id, true);

    lp_idmap *claims = lp_idmap_new();
    if (!stage_selection && !PG_ARGISNULL(1)) {
        int count;
        lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(1), &count);
        for (int i = 0; i < count; i++) lp_idmap_put(claims, ids + i, NULL);
        pfree(ids);
    } else {
        lp_pg_attr_collect_stage_claims(OidIsValid(changed) ? changed : pending, native_id, claims, NULL);
    }

    PgEvaluatedSeries eval = {0};
    if (lp_idmap_count(claims) > 0)
        lp_pg_attr_eval_series_for_claims(pending, native_id, claims, CurrentMemoryContext, &eval);
    lp_idmap_free(claims);

    for (size_t i = 0; i < eval.count; i++) {
        Datum values[5] = { id_datum(&eval.claims[i]), 0, 0, 0, 0 };
        bool missing[5] = { false, true, true, true, true };
        if (eval.present[i]) {
            values[1] = Float8GetDatum(eval.standings[i].rating);
            values[2] = Float8GetDatum(eval.standings[i].deviation);
            values[3] = Float8GetDatum(eval.standings[i].volatility);
            values[4] = Int64GetDatum((int64)eval.standings[i].matches);
            memset(missing, 0, sizeof missing);
        }
        set_put(fcinfo, result, td, values, missing);
        pfree(DatumGetPointer(values[0]));
    }
    if (eval.claims) pfree(eval.claims);
    if (eval.standings) pfree(eval.standings);
    if (eval.present) pfree(eval.present);
    PG_RETURN_NULL();
}

static int consensus_write_cmp(const void *a, const void *b)
{
    const ConsensusWriteItem *x = a, *y = b;
    int c = (x->partition > y->partition) - (x->partition < y->partition);
    return c ? c : lp_id_cmp(&x->claim, &y->claim);
}

typedef struct {
    const ConsensusWriteItem *item;
    AttrNumber a_claim, a_rating, a_dev, a_vol, a_matches;
} ConsensusFillCtx;

static void fill_consensus_slot(TupleTableSlot *old_s, TupleTableSlot *new_s, void *context)
{
    (void)old_s;
    const ConsensusFillCtx *c = context;
    ExecClearTuple(new_s);
    memset(new_s->tts_isnull, 0, sizeof(bool) * (size_t)new_s->tts_tupleDescriptor->natts);
    for (int col = 0; col < new_s->tts_tupleDescriptor->natts; col++)
        if (TupleDescAttr(new_s->tts_tupleDescriptor, col)->attisdropped) new_s->tts_isnull[col] = true;
    new_s->tts_values[c->a_claim - 1] = PointerGetDatum(&c->item->claim);
    new_s->tts_values[c->a_rating - 1] = Float8GetDatum(c->item->standing.rating);
    new_s->tts_values[c->a_dev - 1] = Float8GetDatum(c->item->standing.deviation);
    new_s->tts_values[c->a_vol - 1] = Float8GetDatum(c->item->standing.volatility);
    new_s->tts_values[c->a_matches - 1] = Int64GetDatum((int64)c->item->standing.matches);
    ExecStoreVirtualTuple(new_s);
}

int64 lp_pg_attr_write_consensus_items(ConsensusWriteItem *items, size_t count, Oid native_id)
{
    if (!count) return 0;

    Oid consensus = lp_pg_relation("consensus");
    lp_pg_attr_require_rel_priv(consensus, ACL_SELECT | ACL_INSERT | ACL_UPDATE | ACL_DELETE);
    Relation parent = table_open(consensus, AccessShareLock);
    PartitionKey pkey = RelationGetPartitionKey(parent);
    PartitionDesc pdesc = pkey ? RelationGetPartitionDesc(parent, true) : NULL;
    for (size_t i = 0; i < count; i++) {
        if (!OidIsValid(items[i].partition))
            items[i].partition = lp_pg_enrichment_partition(consensus, pkey, pdesc, PointerGetDatum(&items[i].claim));
    }
    table_close(parent, NoLock);
    lp_sort(items, count, sizeof(*items), consensus_write_cmp);

    const Oid *parts = NULL, *pks = NULL;
    int nparts = lp_pg_canonical_partitions("consensus", &parts, &pks, NULL, NULL);
    size_t array_ids = Min((MaxAllocSize - ARR_OVERHEAD_NONULLS(1)) / sizeof(lp_id), (size_t)LP_PG_SEARCH_ARRAY_CHUNK);
    int64 affected = 0;

    for (size_t p_begin = 0; p_begin < count;) {
        CHECK_FOR_INTERRUPTS();
        size_t p_end = p_begin + 1;
        while (p_end < count && items[p_end].partition == items[p_begin].partition) p_end++;

        Oid partOid = items[p_begin].partition;
        PgRelWriter w;
        lp_pg_attr_writer_open(&w, partOid, false);
        Oid pkOid = InvalidOid;
        for (int p = 0; p < nparts; p++) if (parts[p] == partOid) { pkOid = pks[p]; break; }
        if (!OidIsValid(pkOid)) pkOid = RelationGetPrimaryKeyIndex(w.rel, false);
        if (!OidIsValid(pkOid)) ereport(ERROR, (errmsg("Native consensus: partition has no primary index")));
        Relation idx = index_open(pkOid, AccessShareLock);
        Oid eq_op = get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
        RegProcedure eq_proc = get_opcode(eq_op);

        AttrNumber ac = get_attnum(partOid, "claim");
        AttrNumber ar = get_attnum(partOid, "rating");
        AttrNumber ad = get_attnum(partOid, "deviation");
        AttrNumber av = get_attnum(partOid, "volatility");
        AttrNumber am = get_attnum(partOid, "matches");

        IndexScanDesc scan = index_beginscan(w.rel, idx, w.snap, NULL, 1, 0);
        for (size_t begin = p_begin; begin < p_end;) {
            CHECK_FOR_INTERRUPTS();
            size_t end = Min(p_end, begin + array_ids);
            size_t len = end - begin;

            Datum *vals = palloc(sizeof(Datum) * len);
            for (size_t k = 0; k < len; k++) vals[k] = PointerGetDatum(&items[begin + k].claim);
            ArrayType *wanted = construct_array(vals, (int)len, native_id, sizeof(lp_id), false, TYPALIGN_CHAR);
            pfree(vals);

            ScanKeyData sk;
            ScanKeyEntryInitialize(&sk, SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                                   idx->rd_indcollation[0], eq_proc, PointerGetDatum(wanted));
            index_rescan(scan, &sk, 1, NULL, 0);

            ItemPointerData *existing_tids = palloc0(sizeof(ItemPointerData) * len);
            enum Match { ABSENT, REPLACE, IDENTICAL };
            enum Match *matched = palloc0(sizeof(*matched) * len);
            while (index_getnext_slot(scan, ForwardScanDirection, w.old_slot)) {
                CHECK_FOR_INTERRUPTS();
                bool missing = false;
                Datum vc = slot_getattr(w.old_slot, ac, &missing);
                if (!missing) {
                    ConsensusWriteItem key_item = { .claim = *(const lp_id *)DatumGetPointer(vc), .partition = partOid };
                    ConsensusWriteItem *hit = bsearch(&key_item, items + begin, len, sizeof(*items), consensus_write_cmp);
                    if (hit) {
                        size_t idx_off = (size_t)(hit - (items + begin));
                        existing_tids[idx_off] = w.old_slot->tts_tid;
                        ConsensusFillCtx proposed = {hit, ac, ar, ad, av, am};
                        matched[idx_off] = hit->present && lp_pg_attr_row_matches(&w, fill_consensus_slot, &proposed)
                            ? IDENTICAL : REPLACE;
                    }
                }
                ExecClearTuple(w.old_slot);
            }
            pfree(wanted);

            for (size_t k = 0; k < len; k++) {
                ConsensusFillCtx fctx = { &items[begin + k], ac, ar, ad, av, am };
                if (matched[k] == IDENTICAL) {
                    /* Keep the published claim count independent of heap churn. */
                    affected++;
                } else if (matched[k] == REPLACE) {
                    if (items[begin + k].present) {
                        if (lp_pg_attr_writer_update_tid(&w, &existing_tids[k], fill_consensus_slot, &fctx, false))
                            affected++;
                    } else {
                        if (lp_pg_attr_writer_delete_tid(&w, &existing_tids[k]))
                            affected++;
                    }
                } else if (items[begin + k].present) {
                    TupleTableSlot *ins_slot = lp_pg_attr_writer_acquire_insert_slot(&w);
                    fill_consensus_slot(NULL, ins_slot, &fctx);
                    lp_pg_attr_writer_commit_insert_slot(&w);
                    affected++;
                }
            }
            pfree(existing_tids);
            pfree(matched);
            begin = end;
        }
        index_endscan(scan);
        index_close(idx, NoLock);
        lp_pg_attr_writer_flush_inserts(&w);
        lp_pg_attr_writer_close(&w);
        p_begin = p_end;
    }
    if (affected > 0) CommandCounterIncrement();
    return affected;
}

int64 lp_pg_attr_attest_stage_core(Oid pending_oid, Oid native_id, lp_idmap *claims, uint16_t buckets)
{
    return lp_pg_attr_attest_tiered_ex(pending_oid, native_id, claims, buckets, NULL, PG_RIVALRY_EXPAND);
}

int64 lp_pg_attr_attest_tiered(Oid pending_oid, Oid native_id, lp_idmap *claims, uint16_t buckets, lp_idmap *tiers)
{
    return lp_pg_attr_attest_tiered_ex(pending_oid, native_id, claims, buckets, tiers, PG_RIVALRY_EXPAND);
}

static void lock_new_claim_buckets(const lp_idmap *claims, uint8_t locked[256])
{
    uint8_t want[256] = {0};
    size_t n = lp_idmap_count(claims);
    const lp_id *ckeys = lp_idmap_keys(claims);
    for (size_t i = 0; i < n; i++) {
        uint8_t b = ckeys[i].b[0];
        if (!locked[b]) want[b] = 1;
    }
    for (int b = 0; b < 256; b++) {
        if (want[b]) {
            DirectFunctionCall2(pg_advisory_xact_lock_int4, Int32GetDatum(1279348803), Int32GetDatum(b));
            locked[b] = 1;
        }
    }
}

/* Collect each affected slot before taking bucket locks. A GIN lookup can
 * add members outside the input range. Keep per-probe scratch bounded
 * independently of the size of the publication. */
static void collect_series_slots(lp_idmap *claims,lp_idmap *tiers,PgRivalryEvalMode mode,lp_idmap *slots)
{
    size_t n=lp_idmap_count(claims);
    if (n<=LP_PG_CONSENSUS_CHUNK_CLAIMS) {
        lp_pg_attr_prepare_rivalry_slots(claims,tiers,true,mode,slots);
        return;
    }
    lp_idmap *keys=lp_idmap_new();
    PG_TRY(); {
        for (size_t i=0;i<n;i+=LP_PG_CONSENSUS_CHUNK_CLAIMS) {
            CHECK_FOR_INTERRUPTS();
            size_t take=Min(n-i,(size_t)LP_PG_CONSENSUS_CHUNK_CLAIMS);
            lp_idmap_clear(keys);
            for (size_t j=0;j<take;j++) lp_idmap_put(keys,lp_idmap_key(claims,i+j),NULL);
            lp_pg_attr_prepare_rivalry_slots(keys,tiers,true,mode,slots);
            for (size_t j=take;j<lp_idmap_count(keys);j++)
                lp_idmap_put(claims,lp_idmap_key(keys,j),NULL);
        }
    } PG_FINALLY(); {
        lp_idmap_free(keys);
    } PG_END_TRY();
}

/* Independent claims can be split anywhere. Rivalry groups are solved
 * together. A member nominated from several windows gets one write. */
static lp_id *order_series_groups(lp_idmap *claims,lp_idmap *slots,size_t n)
{
    lp_id *order=palloc_extended(n*sizeof(*order),MCXT_ALLOC_HUGE);
    size_t free_count=0,used=0;
    size_t grouped=slots ? lp_idmap_count(slots) : 0;
    SlotMemberRef *links=grouped ? palloc_extended(grouped*sizeof(*links),MCXT_ALLOC_HUGE) : NULL;
    for (size_t i=0;i<n;i++) {
        CHECK_FOR_INTERRUPTS();
        const lp_id *id=lp_idmap_key(claims,i);
        const PgClaimSlotInfo *slot=slots ? lp_idmap_lookup(slots,id) : NULL;
        if (!slot) order[free_count++]=*id;
        else {
            SlotMemberRef *link=links+used++;
            link->claim_idx=i;
            memcpy(link->key,slot->key,sizeof(link->key));
        }
    }
    if (free_count>1) lp_sort(order,free_count,sizeof(*order),lp_id_cmp);
    if (used>1) lp_sort(links,used,sizeof(*links),slot_member_cmp);
    for (size_t i=0;i<used;i++) order[free_count+i]=*lp_idmap_key(claims,links[i].claim_idx);
    if (links) pfree(links);
    return order;
}

static size_t series_group_end(const lp_id *order,size_t first,size_t total,lp_idmap *slots)
{
    size_t end=Min(total,first+LP_PG_CONSENSUS_CHUNK_CLAIMS);
    if (!slots || end==total) return end;
    const PgClaimSlotInfo *after=lp_idmap_lookup(slots,order+end);
    if (!after) return end;
    while (end>first) {
        const PgClaimSlotInfo *prior=lp_idmap_lookup(slots,order+end-1);
        if (!prior || memcmp(prior->key,after->key,sizeof(after->key))) break;
        end--;
    }
    /* A single slot larger than the transport chunk is indivisible. */
    if (end==first) {
        end=first+LP_PG_CONSENSUS_CHUNK_CLAIMS;
        while (end<total) {
            CHECK_FOR_INTERRUPTS();
            const PgClaimSlotInfo *next=lp_idmap_lookup(slots,order+end);
            if (!next || memcmp(after->key,next->key,sizeof(after->key))) break;
            end++;
        }
    }
    return end;
}

int64 lp_pg_attr_attest_tiered_ex(Oid pending_oid, Oid native_id, lp_idmap *claims, uint16_t buckets,
                                  lp_idmap *tiers, PgRivalryEvalMode rmode)
{
    if (!lp_idmap_count(claims)) return 0;
    (void)buckets;
    uint8_t locked[256]={0};
    lp_idmap *slots=rmode==PG_RIVALRY_ISOLATED ? NULL : lp_idmap_sized(sizeof(PgClaimSlotInfo));
    lp_idmap *group=lp_idmap_new();
    int64 affected=0;
    MemoryContext caller=CurrentMemoryContext;
    MemoryContext work=AllocSetContextCreate(caller,"Native consensus groups",ALLOCSET_DEFAULT_SIZES);
    PG_TRY(); {
        if (slots) {
            PushActiveSnapshot(IsolationUsesXactSnapshot() ? GetTransactionSnapshot() : GetLatestSnapshot());
            PG_TRY(); {
                collect_series_slots(claims,tiers,rmode,slots);
            } PG_FINALLY(); {
                PopActiveSnapshot();
            } PG_END_TRY();
        }
        lock_new_claim_buckets(claims,locked);
        size_t total=lp_idmap_count(claims);
        lp_id *ordered=order_series_groups(claims,slots,total);
        elog(DEBUG1,"Laplace publication: %zu claims, %zu rivalry members",total,slots ? lp_idmap_count(slots) : 0);
        for (size_t first=0;first<total;) {
            CHECK_FOR_INTERRUPTS();
            size_t end=series_group_end(ordered,first,total,slots);
            lp_idmap_clear(group);
            for (size_t i=first;i<end;i++) lp_idmap_put(group,ordered+i,NULL);
            /* The previous write advances the command counter. Never
             * reuse its active snapshot for the next set of index probes. */
            PushActiveSnapshot(IsolationUsesXactSnapshot() ? GetTransactionSnapshot() : GetLatestSnapshot());
            PG_TRY(); {
                MemoryContextSwitchTo(work);
                PgEvaluatedSeries eval={0};
                evaluate_series(pending_oid,native_id,group,tiers,rmode,false,work,&eval,slots);
                if (eval.count) {
                    ConsensusWriteItem *items=palloc_extended(sizeof(*items)*eval.count,MCXT_ALLOC_HUGE);
                    for (size_t i=0;i<eval.count;i++)
                        items[i]=(ConsensusWriteItem){.claim=eval.claims[i],.standing=eval.standings[i],
                            .present=eval.present[i],.partition=InvalidOid,.orig_idx=i};
                    affected+=lp_pg_attr_write_consensus_items(items,eval.count,native_id);
                }
            } PG_FINALLY(); {
                MemoryContextSwitchTo(caller);
                PopActiveSnapshot();
                MemoryContextReset(work);
            } PG_END_TRY();
            first=end;
        }
        pfree(ordered);
    } PG_FINALLY(); {
        MemoryContextSwitchTo(caller);
        MemoryContextDelete(work);
        lp_idmap_free(group);
        if (slots) lp_idmap_free(slots);
    } PG_END_TRY();
    return affected;
}

/* Reconcile rivalry-slot claims staged in an UNLOGGED pending table (including
 * partitioned stage.lp_pending_*) after parallel bucket attestation waves commit. */
PG_FUNCTION_INFO_V1(laplace_attest_rivalry_stage);
Datum laplace_attest_rivalry_stage(PG_FUNCTION_ARGS)
{
    if (PG_ARGISNULL(0))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_attest_rivalry_stage requires an UNLOGGED pending stage table")));
    Oid pending_oid = PG_GETARG_OID(0);
    lp_pg_attr_require_stage_kind_ex(pending_oid, true, true,
                                     "laplace_attest_rivalry_stage requires an UNLOGGED pending stage table");
    lp_pg_attr_require_rel_priv(pending_oid, ACL_SELECT);

    Oid physicality = lp_pg_relation("physicality");
    Oid native_id = get_atttype(physicality, get_attnum(physicality, "entity"));

    lp_idmap *staged = lp_idmap_new();
    Relation pending_rel = table_open(pending_oid, AccessShareLock);
    if (pending_rel->rd_rel->relkind == RELKIND_PARTITIONED_TABLE) {
        PartitionDesc pdesc = RelationGetPartitionDesc(pending_rel, true);
        int nparts = pdesc ? pdesc->nparts : 0;
        Oid *leaf_oids = nparts > 0 ? palloc(sizeof(Oid) * (size_t)nparts) : NULL;
        for (int p = 0; p < nparts; p++) leaf_oids[p] = pdesc->oids[p];
        table_close(pending_rel, NoLock);
        for (int p = 0; p < nparts; p++)
            lp_pg_attr_collect_stage_claims(leaf_oids[p], native_id, staged, NULL);
        if (leaf_oids) pfree(leaf_oids);
    } else {
        table_close(pending_rel, NoLock);
        lp_pg_attr_collect_stage_claims(pending_oid, native_id, staged, NULL);
    }

    int64 affected = 0;
    if (lp_idmap_count(staged) > 0) {
        lp_idmap *slot_claims = lp_idmap_sized(sizeof(PgClaimSlotInfo));
        lp_pg_attr_prepare_rivalry_slots(staged, NULL, false, PG_RIVALRY_GROUP_ONLY, slot_claims);
        lp_idmap_free(staged);
        staged = NULL;

        if (lp_idmap_count(slot_claims) > 0) {
            lp_idmap *rivalry_only = lp_idmap_new();
            size_t ns = lp_idmap_count(slot_claims);
            for (size_t i = 0; i < ns; i++)
                lp_idmap_put(rivalry_only, lp_idmap_key(slot_claims, i), NULL);
            lp_idmap_free(slot_claims);
            slot_claims = NULL;
            affected = lp_pg_attr_attest_tiered_ex(InvalidOid, native_id, rivalry_only, 0xFFFFu,
                                                   NULL, PG_RIVALRY_EXPAND);
            lp_idmap_free(rivalry_only);
        } else {
            lp_idmap_free(slot_claims);
        }
    } else {
        lp_idmap_free(staged);
    }
    PG_RETURN_INT64(affected);
}

PG_FUNCTION_INFO_V1(laplace_attest_stage);
Datum laplace_attest_stage(PG_FUNCTION_ARGS)
{
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_attest_stage requires an UNLOGGED changed-claim table")));
    Oid pending = PG_GETARG_OID(0);
    Oid changed = PG_GETARG_OID(1);
    lp_pg_attr_require_stage_kind(changed, true, "laplace_attest_stage requires an UNLOGGED changed-claim table");
    Oid physicality = lp_pg_relation("physicality");
    Oid native_id = get_atttype(physicality, get_attnum(physicality, "entity"));
    pending = lp_pg_attr_series_stage(pending, "claim", native_id, false);
    changed = lp_pg_attr_series_stage(changed, "claim", native_id, true);

    lp_idmap *claims = lp_idmap_new();
    uint16_t buckets = 0;
    lp_pg_attr_collect_stage_claims(changed, native_id, claims, &buckets);
    int64 affected = lp_pg_attr_attest_stage_core(pending, native_id, claims, buckets);
    lp_idmap_free(claims);
    PG_RETURN_INT64(affected);
}

