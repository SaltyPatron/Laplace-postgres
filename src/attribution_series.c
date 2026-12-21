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

/* Group the client-computed claim set once. Only the stored carrier and
 * kind mask establish a claim. A different structural altitude can occur
 * for an existing ID, so resolve any misses together across partitions. */
static void verify_claim_set(lp_idmap *claims, lp_idmap *tiers)
{
    const lp_id *ids = lp_idmap_keys(claims);
    size_t count = lp_idmap_count(claims);
    PgClaimFrontier verified = {0};
    lp_pg_claim_bind(&verified.binding);
    if (!tiers) {
        lp_pg_lookup_paths(ids, count, true, lp_pg_claim_frontier_row, &verified);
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
        verified.front = lp_idmap_new();
        for (int level = 1; level < 256; level++) {
            if (sizes[level])
                lp_pg_lookup_paths_tiers(ordered + starts[level], sizes[level], true, level, level,
                                         lp_pg_claim_frontier_row, &verified);
        }
        size_t misses = sizes[0];
        if (lp_idmap_count(verified.front) != count - sizes[0]) {
            for (size_t i = sizes[0]; i < count; i++)
                if (lp_idmap_find(verified.front, ordered + i) < 0) ordered[misses++] = ordered[i];
            ereport(WARNING, (errmsg("claim verification: %llu tier misses require cross-partition lookup",
                                    (unsigned long long)(misses - sizes[0]))));
        }
        if (misses) lp_pg_lookup_paths(ordered, misses, true, lp_pg_claim_frontier_row, &verified);
        size_t distinct = lp_idmap_count(verified.front);
        lp_idmap_free(verified.front);
        if (distinct != count) lp_pg_attr_series_invalid();
    }
    MemoryContextDelete(verified.binding.context);
    if (verified.found != count) lp_pg_attr_series_invalid();
}

static void eval_series(Oid pending_oid, Oid native_id, lp_idmap *claims, lp_idmap *tiers,
                        MemoryContext result_ctx, PgEvaluatedSeries *out)
{
    memset(out, 0, sizeof *out);
    size_t count = lp_idmap_count(claims);
    if (!count) return;

    MemoryContext caller = CurrentMemoryContext;
    MemoryContext context = AllocSetContextCreate(caller, "Native series batch", ALLOCSET_DEFAULT_SIZES);
    MemoryContextSwitchTo(context);
    PgSeriesBatch *batch = palloc0(sizeof *batch);
    MemoryContextCallback *cleanup = palloc(sizeof *cleanup);
    *cleanup = (MemoryContextCallback){ .func = lp_pg_attr_series_batch_free, .arg = batch };
    MemoryContextRegisterResetCallback(context, cleanup);
    batch->claims = claims;
    batch->witnesses = lp_idmap_sized(sizeof(PgSeriesWitness));
    batch->pending = lp_strmap_sized(1);
    batch->pairs = lp_strmap_sized(1);
    batch->trusts = lp_strmap_sized(sizeof(double));

    verify_claim_set(claims, tiers);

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

    lp_id *ordered = MemoryContextAlloc(result_ctx, count * sizeof(lp_id));
    lp_standing *standings = MemoryContextAllocZero(result_ctx, count * sizeof(lp_standing));
    bool *present = MemoryContextAllocZero(result_ctx, count * sizeof(bool));
    memcpy(ordered, lp_idmap_keys(batch->claims), count * sizeof(lp_id));
    lp_sort(ordered, count, sizeof(lp_id), lp_id_cmp);

    size_t at = 0;
    for (size_t i = 0; i < count; i++) {
        CHECK_FOR_INTERRUPTS();
        batch->entries.n = 0;
        while (at < batch->observations.n && lp_id_eq(&batch->observations.v[at].claim, ordered + i)) {
            const PgSeriesObservation *o = batch->observations.v + at++;
            lp_id root = lp_pg_attr_series_root(batch, o->has_lineage ? o->lineage : o->witness);
            double wins = fmin((double)o->games, fmax(0.0, (double)o->games * o->score));
            lp_series_entry entry;
            if (!lp_series_attested(root, (double)o->games, wins, o->trust, &entry))
                lp_pg_attr_series_invalid();
            lp_push(&batch->entries, entry);
        }
        if (batch->entries.n) {
            lp_standing standing = {0};
            if (!lp_series(batch->entries.v, batch->entries.n, &standing) || standing.matches > PG_INT64_MAX) {
                int saved_errno = errno;
                const lp_series_entry *e0 = batch->entries.v;
                ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
                                errmsg("laplace_series: invalid or non-convergent rooted series"),
                                errdetail("errno=%d entries=%zu matches=%llu e0=(games=%llu wins=%.17g trust=%.17g wdev=%.17g opp=%.17g/%.17g)",
                                          saved_errno, batch->entries.n, (unsigned long long)standing.matches,
                                          (unsigned long long)e0->games, e0->wins, e0->trust,
                                          e0->witness_deviation, e0->opponent.rating, e0->opponent.deviation)));
            }
            standings[i] = standing;
            present[i] = true;
        }
    }

    batch->claims = NULL; /* Caller owns lifetime of claims map if separate */
    MemoryContextSwitchTo(caller);
    MemoryContextDelete(context);

    out->claims = ordered;
    out->standings = standings;
    out->present = present;
    out->count = count;
}

void lp_pg_attr_eval_series_for_claims(Oid pending_oid, Oid native_id, lp_idmap *claims,
                                       MemoryContext result_ctx, PgEvaluatedSeries *out)
{
    eval_series(pending_oid, native_id, claims, NULL, result_ctx, out);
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

    for (size_t begin = 0; begin < count;) {
        CHECK_FOR_INTERRUPTS();
        size_t end = begin + 1;
        while (end < count && items[end].partition == items[begin].partition) end++;
        if (end - begin > array_ids) end = begin + array_ids;
        size_t len = end - begin;

        Oid partOid = items[begin].partition;
        PgRelWriter w;
        lp_pg_attr_writer_open(&w, partOid, false);
        Oid pkOid = InvalidOid;
        for (int p = 0; p < nparts; p++) if (parts[p] == partOid) { pkOid = pks[p]; break; }
        if (!OidIsValid(pkOid)) pkOid = RelationGetPrimaryKeyIndex(w.rel, false);
        if (!OidIsValid(pkOid)) ereport(ERROR, (errmsg("Native consensus: partition has no primary index")));
        Relation idx = index_open(pkOid, AccessShareLock);

        AttrNumber ac = get_attnum(partOid, "claim");
        AttrNumber ar = get_attnum(partOid, "rating");
        AttrNumber ad = get_attnum(partOid, "deviation");
        AttrNumber av = get_attnum(partOid, "volatility");
        AttrNumber am = get_attnum(partOid, "matches");

        Datum *vals = palloc(sizeof(Datum) * len);
        for (size_t k = 0; k < len; k++) vals[k] = PointerGetDatum(&items[begin + k].claim);
        ArrayType *wanted = construct_array(vals, (int)len, native_id, sizeof(lp_id), false, TYPALIGN_CHAR);
        pfree(vals);

        Oid eq_op = get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
        ScanKeyData sk;
        ScanKeyEntryInitialize(&sk, SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                               idx->rd_indcollation[0], get_opcode(eq_op), PointerGetDatum(wanted));
        IndexScanDesc scan = index_beginscan(w.rel, idx, w.snap, NULL, 1, 0);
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
        index_endscan(scan);
        pfree(wanted);
        index_close(idx, NoLock);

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
        lp_pg_attr_writer_flush_inserts(&w);
        pfree(existing_tids);
        pfree(matched);
        lp_pg_attr_writer_close(&w);
        begin = end;
    }
    if (affected > 0) CommandCounterIncrement();
    return affected;
}

int64 lp_pg_attr_attest_stage_core(Oid pending_oid, Oid native_id, lp_idmap *claims, uint16_t buckets)
{
    return lp_pg_attr_attest_tiered(pending_oid, native_id, claims, buckets, NULL);
}

int64 lp_pg_attr_attest_tiered(Oid pending_oid, Oid native_id, lp_idmap *claims, uint16_t buckets, lp_idmap *tiers)
{
    size_t total = lp_idmap_count(claims);
    if (total == 0) return 0;

    for (int h = 0; h < 16; h++)
        if (buckets & (uint16_t)(1u << h))
            DirectFunctionCall2(pg_advisory_xact_lock_int4, Int32GetDatum(1279348803), Int32GetDatum(h));

    int64 affected = 0;
    PushActiveSnapshot(GetTransactionSnapshot());
    PG_TRY(); {
        if (total <= LP_PG_CONSENSUS_CHUNK_CLAIMS) {
            PgEvaluatedSeries eval = {0};
            eval_series(pending_oid, native_id, claims, tiers, CurrentMemoryContext, &eval);
            if (eval.count > 0) {
                ConsensusWriteItem *items = palloc_extended(sizeof(*items) * eval.count, MCXT_ALLOC_HUGE);
                for (size_t i = 0; i < eval.count; i++) {
                    items[i] = (ConsensusWriteItem){
                        .claim = eval.claims[i],
                        .standing = eval.standings[i],
                        .present = eval.present[i],
                        .partition = InvalidOid,
                        .orig_idx = i
                    };
                }
                affected = lp_pg_attr_write_consensus_items(items, eval.count, native_id);
                pfree(items);
            }
            if (eval.claims) pfree(eval.claims);
            if (eval.standings) pfree(eval.standings);
            if (eval.present) pfree(eval.present);
        } else {
            /* Bound per-wave consensus evaluation and B-tree upsert memory on multi-million-claim
             * ingests while keeping each 64K-claim wave ordered by ID for sequential leaf access. */
            lp_id *sorted = palloc_extended(sizeof(lp_id) * total, MCXT_ALLOC_HUGE);
            memcpy(sorted, lp_idmap_keys(claims), sizeof(lp_id) * total);
            lp_sort(sorted, total, sizeof(lp_id), lp_id_cmp);

            MemoryContext caller = CurrentMemoryContext;
            MemoryContext chunk_ctx = AllocSetContextCreate(caller, "Native consensus chunk", ALLOCSET_DEFAULT_SIZES);
            lp_idmap *chunk_claims = NULL;
            PG_TRY(); {
                for (size_t off = 0; off < total; off += LP_PG_CONSENSUS_CHUNK_CLAIMS) {
                    CHECK_FOR_INTERRUPTS();
                    size_t nchunk = Min((size_t)LP_PG_CONSENSUS_CHUNK_CLAIMS, total - off);
                    chunk_claims = lp_idmap_new();
                    for (size_t i = 0; i < nchunk; i++)
                        lp_idmap_put(chunk_claims, &sorted[off + i], NULL);

                    MemoryContextSwitchTo(chunk_ctx);
                    PgEvaluatedSeries eval = {0};
                    eval_series(pending_oid, native_id, chunk_claims, tiers, chunk_ctx, &eval);
                    lp_idmap_free(chunk_claims);
                    chunk_claims = NULL;

                    if (eval.count > 0) {
                        ConsensusWriteItem *items = palloc_extended(sizeof(*items) * eval.count, MCXT_ALLOC_HUGE);
                        for (size_t i = 0; i < eval.count; i++) {
                            items[i] = (ConsensusWriteItem){
                                .claim = eval.claims[i],
                                .standing = eval.standings[i],
                                .present = eval.present[i],
                                .partition = InvalidOid,
                                .orig_idx = i
                            };
                        }
                        affected += lp_pg_attr_write_consensus_items(items, eval.count, native_id);
                    }
                    MemoryContextSwitchTo(caller);
                    MemoryContextReset(chunk_ctx);
                }
            } PG_FINALLY(); {
                if (chunk_claims) lp_idmap_free(chunk_claims);
                MemoryContextSwitchTo(caller);
                MemoryContextDelete(chunk_ctx);
                pfree(sorted);
            } PG_END_TRY();
        }
    } PG_FINALLY(); {
        PopActiveSnapshot();
    } PG_END_TRY();

    return affected;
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

PG_FUNCTION_INFO_V1(laplace_attest_series);
Datum laplace_attest_series(PG_FUNCTION_ARGS)
{
    if (PG_ARGISNULL(0))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_attest_series requires an UNLOGGED stage table")));
    Oid pending = PG_GETARG_OID(0);
    lp_pg_attr_require_stage_kind(pending, false, "laplace_attest_series requires an UNLOGGED stage table");
    Oid physicality = lp_pg_relation("physicality");
    Oid native_id = get_atttype(physicality, get_attnum(physicality, "entity"));
    pending = lp_pg_attr_series_stage(pending, "claim", native_id, false);

    lp_idmap *claims = lp_idmap_new();
    uint16_t buckets = 0;
    if (!PG_ARGISNULL(1)) {
        int count;
        lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(1), &count);
        for (int i = 0; i < count; i++) {
            lp_idmap_put(claims, ids + i, NULL);
            buckets |= (uint16_t)(1u << (ids[i].b[0] >> 4));
        }
        pfree(ids);
    } else {
        lp_pg_attr_collect_stage_claims(pending, native_id, claims, &buckets);
    }
    int64 affected = lp_pg_attr_attest_stage_core(pending, native_id, claims, buckets);
    lp_idmap_free(claims);
    PG_RETURN_INT64(affected);
}

typedef struct {
    lp_id claim, witness, lineage;
    int64 games, tokens;
    double wins, trust;
    int32 pos;
    bool has_lin, has_pos;
    ItemPointerData tid;
    bool found;
} AccDeltaRow;

typedef struct {
    const AccDeltaRow *row;
    AttrNumber a_claim, a_wit, a_lin, a_games, a_tok, a_score, a_pos, a_trust, a_wins;
    Oid t_games, t_tok, t_score, t_pos, t_trust, t_wins;
} AccWriteCtx;

static void write_acc_update(TupleTableSlot *old_s, TupleTableSlot *new_s, void *context)
{
    const AccWriteCtx *c = context;
    const AccDeltaRow *d = c->row;
    ExecClearTuple(new_s);
    int natts = new_s->tts_tupleDescriptor->natts;
    for (int col = 0; col < natts; col++) {
        new_s->tts_values[col] = old_s->tts_values[col];
        new_s->tts_isnull[col] = old_s->tts_isnull[col];
    }

    bool nul;
    int64 pg = lp_pg_attr_read_int64_slot(old_s, c->a_games, c->t_games, &nul);
    int64 pt = lp_pg_attr_read_int64_slot(old_s, c->a_tok, c->t_tok, &nul);
    double pw = lp_pg_attr_read_float8_slot(old_s, c->a_wins, c->t_wins, &nul);
    bool pp_null = false;
    int32 pp = 0;
    Datum vpp = slot_getattr(old_s, c->a_pos, &pp_null);
    if (!pp_null) pp = DatumGetInt32(vpp);

    int64 ng = pg + d->games;
    int64 nt = pt + d->tokens;
    double nw = fmin((double)ng, fmax(0.0, pw + d->wins));
    double nscore = fmin(1.0, fmax(0.0, nw / (double)ng));
    bool npos_null;
    int32 npos = 0;
    if (pp_null || pp <= 0) {
        npos_null = !d->has_pos;
        npos = d->pos;
    } else if (!d->has_pos || d->pos <= 0) {
        npos_null = false;
        npos = pp;
    } else {
        npos_null = false;
        npos = Min(pp, d->pos);
    }

    new_s->tts_values[c->a_games - 1] = Int64GetDatum(ng); new_s->tts_isnull[c->a_games - 1] = false;
    new_s->tts_values[c->a_tok - 1] = Int64GetDatum(nt); new_s->tts_isnull[c->a_tok - 1] = false;
    new_s->tts_values[c->a_wins - 1] = Float8GetDatum(nw); new_s->tts_isnull[c->a_wins - 1] = false;
    new_s->tts_values[c->a_score - 1] = Float8GetDatum(nscore); new_s->tts_isnull[c->a_score - 1] = false;
    new_s->tts_values[c->a_pos - 1] = npos_null ? (Datum)0 : Int32GetDatum(npos);
    new_s->tts_isnull[c->a_pos - 1] = npos_null;
    new_s->tts_values[c->a_trust - 1] = Float8GetDatum(d->trust); new_s->tts_isnull[c->a_trust - 1] = false;
    ExecStoreVirtualTuple(new_s);
}

static int acc_update_tid_cmp(const void *a, const void *b)
{
    const AccDeltaRow *x = *(const AccDeltaRow *const *)a;
    const AccDeltaRow *y = *(const AccDeltaRow *const *)b;
    BlockNumber bx = ItemPointerGetBlockNumber(&x->tid);
    BlockNumber by = ItemPointerGetBlockNumber(&y->tid);
    if (bx != by) return bx < by ? -1 : 1;
    OffsetNumber ox = ItemPointerGetOffsetNumber(&x->tid);
    OffsetNumber oy = ItemPointerGetOffsetNumber(&y->tid);
    return (ox > oy) - (ox < oy);
}

static int acc_insert_key_cmp(const void *a, const void *b)
{
    const AccDeltaRow *x = *(const AccDeltaRow *const *)a;
    const AccDeltaRow *y = *(const AccDeltaRow *const *)b;
    int c = memcmp(x->claim.b, y->claim.b, 16);
    if (c) return c;
    c = memcmp(x->witness.b, y->witness.b, 16);
    if (c) return c;
    if (x->has_lin != y->has_lin) return x->has_lin ? -1 : 1;
    return x->has_lin ? memcmp(x->lineage.b, y->lineage.b, 16) : 0;
}

int64 lp_pg_attr_accumulate_series_core(Oid pending_oid, Oid delta_oid, Oid affected_oid, const char *caller_name)
{
    if (!OidIsValid(pending_oid) || !OidIsValid(delta_oid) || pending_oid == delta_oid ||
        (OidIsValid(affected_oid) && (affected_oid == pending_oid || affected_oid == delta_oid)))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("%s requires distinct UNLOGGED stage tables", caller_name)));

    lp_pg_attr_require_stage_kind(pending_oid, false, "laplace_accumulate_series requires distinct UNLOGGED stage tables");
    lp_pg_attr_require_stage_kind(delta_oid, false, "laplace_accumulate_series requires distinct UNLOGGED stage tables");
    lp_pg_attr_require_rel_priv(pending_oid, ACL_SELECT | ACL_INSERT | ACL_UPDATE);
    lp_pg_attr_require_rel_priv(delta_oid, OidIsValid(affected_oid) ? (ACL_SELECT | ACL_TRUNCATE) : ACL_SELECT);
    if (OidIsValid(affected_oid)) {
        lp_pg_attr_require_stage_kind(affected_oid, true, "laplace_stage_flush_claims requires distinct UNLOGGED stage tables");
        lp_pg_attr_require_rel_priv(affected_oid, ACL_SELECT | ACL_INSERT);
    }

    Oid physicality = lp_pg_relation("physicality");
    Oid native_id = get_atttype(physicality, get_attnum(physicality, "entity"));

    Relation delta = table_open(delta_oid, AccessShareLock);
    AttrNumber dc = lp_pg_attr_require_attnum(delta_oid, "claim", native_id, NULL);
    AttrNumber dw = lp_pg_attr_require_attnum(delta_oid, "witness", native_id, NULL);
    AttrNumber dl = lp_pg_attr_require_attnum(delta_oid, "lineage", native_id, NULL);
    AttrNumber dg = lp_pg_attr_require_attnum(delta_oid, "games", InvalidOid, NULL);
    AttrNumber dt = lp_pg_attr_require_attnum(delta_oid, "tokens", InvalidOid, NULL);
    AttrNumber dpos = lp_pg_attr_require_attnum(delta_oid, "position", INT4OID, NULL);
    AttrNumber dtr = lp_pg_attr_require_attnum(delta_oid, "trust", InvalidOid, NULL);
    AttrNumber dwins = lp_pg_attr_require_attnum(delta_oid, "wins", InvalidOid, NULL);
    Oid tdg = get_atttype(delta_oid, dg), tdt = get_atttype(delta_oid, dt);
    Oid tdtr = get_atttype(delta_oid, dtr), tdwins = get_atttype(delta_oid, dwins);

    lp_vec(AccDeltaRow) incoming = {0};
    lp_strmap *seen = lp_strmap_sized(1);
    Snapshot snap = GetActiveSnapshot();
    TableScanDesc dscan = table_beginscan(delta, snap, 0, NULL);
    TupleTableSlot *dslot = table_slot_create(delta, NULL);
    while (table_scan_getnextslot(dscan, ForwardScanDirection, dslot)) {
        CHECK_FOR_INTERRUPTS();
        bool nul;
        AccDeltaRow r = {0};
        Datum v = slot_getattr(dslot, dc, &nul);
        if (nul) ereport(ERROR, (errcode(ERRCODE_NOT_NULL_VIOLATION), errmsg("null value in column \"claim\"")));
        memcpy(r.claim.b, DatumGetPointer(v), 16);
        v = slot_getattr(dslot, dw, &nul);
        if (nul) ereport(ERROR, (errcode(ERRCODE_NOT_NULL_VIOLATION), errmsg("null value in column \"witness\"")));
        memcpy(r.witness.b, DatumGetPointer(v), 16);
        v = slot_getattr(dslot, dl, &nul);
        r.has_lin = !nul;
        if (!nul) memcpy(r.lineage.b, DatumGetPointer(v), 16);
        r.games = lp_pg_attr_read_int64_slot(dslot, dg, tdg, &nul);
        if (nul) ereport(ERROR, (errcode(ERRCODE_NOT_NULL_VIOLATION), errmsg("null value in column \"games\"")));
        r.tokens = lp_pg_attr_read_int64_slot(dslot, dt, tdt, &nul);
        if (nul) ereport(ERROR, (errcode(ERRCODE_NOT_NULL_VIOLATION), errmsg("null value in column \"tokens\"")));
        v = slot_getattr(dslot, dpos, &nul);
        r.has_pos = !nul;
        if (!nul) r.pos = DatumGetInt32(v);
        r.trust = lp_pg_attr_read_float8_slot(dslot, dtr, tdtr, &nul);
        if (nul) ereport(ERROR, (errcode(ERRCODE_NOT_NULL_VIOLATION), errmsg("null value in column \"trust\"")));
        r.wins = lp_pg_attr_read_float8_slot(dslot, dwins, tdwins, &nul);
        if (nul) ereport(ERROR, (errcode(ERRCODE_NOT_NULL_VIOLATION), errmsg("null value in column \"wins\"")));

        uint8_t key[49];
        lp_pg_attr_cwl_key_pack(key, &r.claim, &r.witness, r.has_lin, &r.lineage);
        bool fresh = false;
        lp_strmap_put(seen, key, sizeof key, &fresh);
        if (!fresh)
            ereport(ERROR, (errcode(ERRCODE_CARDINALITY_VIOLATION),
                            errmsg("ON CONFLICT DO UPDATE command cannot affect row a second time")));
        lp_push(&incoming, r);
        ExecClearTuple(dslot);
    }
    ExecDropSingleTupleTableSlot(dslot);
    table_endscan(dscan);
    table_close(delta, NoLock);
    lp_strmap_free(seen);

    if (!incoming.n) { lp_vec_free(&incoming); return 0; }

    PgRelWriter w;
    lp_pg_attr_writer_open(&w, pending_oid, true);
    AttrNumber ac = lp_pg_attr_require_attnum(pending_oid, "claim", native_id, NULL);
    AttrNumber aw = lp_pg_attr_require_attnum(pending_oid, "witness", native_id, NULL);
    AttrNumber al = lp_pg_attr_require_attnum(pending_oid, "lineage", native_id, NULL);
    AttrNumber ag = lp_pg_attr_require_attnum(pending_oid, "games", INT8OID, NULL);
    AttrNumber atok = lp_pg_attr_require_attnum(pending_oid, "tokens", INT8OID, NULL);
    AttrNumber ascore = lp_pg_attr_require_attnum(pending_oid, "score", FLOAT8OID, NULL);
    AttrNumber apos = lp_pg_attr_require_attnum(pending_oid, "position", INT4OID, NULL);
    AttrNumber atrust = lp_pg_attr_require_attnum(pending_oid, "trust", FLOAT8OID, NULL);
    AttrNumber awins = lp_pg_attr_require_attnum(pending_oid, "wins", FLOAT8OID, NULL);

    Oid idxOid = lp_pg_attr_find_cwl_index(w.rel, ac, aw, al, true);
    if (!OidIsValid(idxOid))
        ereport(ERROR, (errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
                        errmsg("there is no unique or exclusion constraint matching the ON CONFLICT specification")));
    {
        lp_strmap *inc_map = lp_strmap_sized(sizeof(size_t));
        lp_idmap *probe_claims = lp_idmap_new();
        for (size_t i = 0; i < incoming.n; i++) {
            const AccDeltaRow *d = &incoming.v[i];
            uint8_t key[49];
            lp_pg_attr_cwl_key_pack(key, &d->claim, &d->witness, d->has_lin, &d->lineage);
            size_t *slot_idx = lp_strmap_get(inc_map, key, sizeof key, NULL);
            *slot_idx = i;
            lp_idmap_put(probe_claims, &d->claim, NULL);
        }
        size_t nprobe = lp_idmap_count(probe_claims);
        lp_id *pkeys = palloc(sizeof(lp_id) * nprobe);
        memcpy(pkeys, lp_idmap_keys(probe_claims), sizeof(lp_id) * nprobe);
        lp_idmap_free(probe_claims);
        lp_sort(pkeys, nprobe, sizeof(lp_id), lp_id_cmp);

        Relation idx = index_open(idxOid, AccessShareLock);
        Oid eq_op = get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
        RegProcedure eq_proc = get_opcode(eq_op);
        IndexScanDesc iscan = index_beginscan(w.rel, idx, w.snap, NULL, 1, 0);
        size_t array_ids = Min((MaxAllocSize - ARR_OVERHEAD_NONULLS(1)) / sizeof(lp_id), (size_t)LP_PG_SEARCH_ARRAY_CHUNK);
        for (size_t off = 0; off < nprobe; off += array_ids) {
            CHECK_FOR_INTERRUPTS();
            size_t chunk = Min(array_ids, nprobe - off);
            ArrayType *wanted = id_array_of(native_id, pkeys + off, (int)chunk);
            ScanKeyData sk;
            ScanKeyEntryInitialize(&sk, SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                                   idx->rd_indcollation[0], eq_proc, PointerGetDatum(wanted));
            index_rescan(iscan, &sk, 1, NULL, 0);
            while (index_getnext_slot(iscan, ForwardScanDirection, w.old_slot)) {
                CHECK_FOR_INTERRUPTS();
                bool mc = false, mw = false, ml = false;
                Datum vc = slot_getattr(w.old_slot, ac, &mc);
                Datum vw = slot_getattr(w.old_slot, aw, &mw);
                Datum vl = slot_getattr(w.old_slot, al, &ml);
                if (!mc && !mw) {
                    uint8_t key[49];
                    lp_pg_attr_cwl_key_pack(key, (const lp_id *)DatumGetPointer(vc), (const lp_id *)DatumGetPointer(vw),
                                            !ml, ml ? NULL : (const lp_id *)DatumGetPointer(vl));
                    size_t *match = lp_strmap_lookup(inc_map, key, sizeof key);
                    if (match) {
                        incoming.v[*match].tid = w.old_slot->tts_tid;
                        incoming.v[*match].found = true;
                    }
                }
                ExecClearTuple(w.old_slot);
            }
            pfree(wanted);
        }
        index_endscan(iscan);
        index_close(idx, NoLock);
        pfree(pkeys);
        lp_strmap_free(inc_map);
    }

    bool *assigned = palloc0(sizeof(bool) * (size_t)w.td->natts);
    assigned[ac - 1] = assigned[aw - 1] = assigned[al - 1] = assigned[ag - 1] = true;
    assigned[atok - 1] = assigned[ascore - 1] = assigned[apos - 1] = assigned[atrust - 1] = assigned[awins - 1] = true;

    int64 affected = 0;
    AccWriteCtx ctx = {
        .a_claim = ac, .a_wit = aw, .a_lin = al, .a_games = ag, .a_tok = atok,
        .a_score = ascore, .a_pos = apos, .a_trust = atrust, .a_wins = awins,
        .t_games = INT8OID, .t_tok = INT8OID, .t_score = FLOAT8OID, .t_pos = INT4OID,
        .t_trust = FLOAT8OID, .t_wins = FLOAT8OID
    };
    /* Partition incoming rows into heap-ordered updates (sequential page sweep,
     * HOT-friendly) and key-ordered inserts (sequential B-tree leaf insertion). */
    AccDeltaRow **updates = palloc(sizeof(AccDeltaRow *) * incoming.n);
    AccDeltaRow **inserts = palloc(sizeof(AccDeltaRow *) * incoming.n);
    size_t nupd = 0, nins = 0;
    for (size_t i = 0; i < incoming.n; i++) {
        if (incoming.v[i].found) updates[nupd++] = &incoming.v[i];
        else inserts[nins++] = &incoming.v[i];
    }
    if (nupd > 1) lp_sort(updates, nupd, sizeof(AccDeltaRow *), acc_update_tid_cmp);
    if (nins > 1) lp_sort(inserts, nins, sizeof(AccDeltaRow *), acc_insert_key_cmp);
    for (size_t i = 0; i < nupd; i++) {
        CHECK_FOR_INTERRUPTS();
        ctx.row = updates[i];
        if (lp_pg_attr_writer_update_tid(&w, &updates[i]->tid, write_acc_update, &ctx, true))
            affected++;
    }
    for (size_t i = 0; i < nins; i++) {
        CHECK_FOR_INTERRUPTS();
        const AccDeltaRow *d = inserts[i];
        TupleTableSlot *ins_slot = lp_pg_attr_writer_acquire_insert_slot(&w);
        ExecClearTuple(ins_slot);
        lp_pg_attr_writer_fill_unset_slot(&w, ins_slot, assigned);
        ins_slot->tts_values[ac - 1] = PointerGetDatum(&d->claim); ins_slot->tts_isnull[ac - 1] = false;
        ins_slot->tts_values[aw - 1] = PointerGetDatum(&d->witness); ins_slot->tts_isnull[aw - 1] = false;
        ins_slot->tts_values[al - 1] = d->has_lin ? PointerGetDatum(&d->lineage) : (Datum)0;
        ins_slot->tts_isnull[al - 1] = !d->has_lin;
        ins_slot->tts_values[ag - 1] = Int64GetDatum(d->games); ins_slot->tts_isnull[ag - 1] = false;
        ins_slot->tts_values[atok - 1] = Int64GetDatum(d->tokens); ins_slot->tts_isnull[atok - 1] = false;
        ins_slot->tts_values[awins - 1] = Float8GetDatum(d->wins); ins_slot->tts_isnull[awins - 1] = false;
        ins_slot->tts_values[ascore - 1] = Float8GetDatum(d->wins / (double)d->games); ins_slot->tts_isnull[ascore - 1] = false;
        ins_slot->tts_values[apos - 1] = d->has_pos ? Int32GetDatum(d->pos) : (Datum)0;
        ins_slot->tts_isnull[apos - 1] = !d->has_pos;
        ins_slot->tts_values[atrust - 1] = Float8GetDatum(d->trust); ins_slot->tts_isnull[atrust - 1] = false;
        ExecStoreVirtualTuple(ins_slot);
        lp_pg_attr_writer_commit_insert_slot(&w);
        affected++;
    }
    pfree(updates);
    pfree(inserts);
    lp_pg_attr_writer_flush_inserts(&w);
    pfree(assigned);
    lp_pg_attr_writer_close(&w);

    if (OidIsValid(affected_oid)) {
        lp_idmap *uniq_claims = lp_idmap_new();
        for (size_t i = 0; i < incoming.n; i++)
            lp_idmap_put(uniq_claims, &incoming.v[i].claim, NULL);
        size_t nu = lp_idmap_count(uniq_claims);
        lp_id *sorted_u = palloc(sizeof(lp_id) * (nu ? nu : 1));
        if (nu) {
            memcpy(sorted_u, lp_idmap_keys(uniq_claims), sizeof(lp_id) * nu);
            lp_sort(sorted_u, nu, sizeof(lp_id), lp_id_cmp);
        }
        lp_idmap_free(uniq_claims);
        bool *present_aff = palloc0(nu ? nu : 1);

        PgRelWriter aw_rel;
        lp_pg_attr_writer_open(&aw_rel, affected_oid, true);
        AttrNumber ac_aff = lp_pg_attr_require_attnum(affected_oid, "claim", native_id, NULL);
        Oid aff_idx = lp_pg_attr_find_claim_btree_index(aw_rel.rel, ac_aff);
        if (OidIsValid(aff_idx)) {
            Relation aidx = index_open(aff_idx, AccessShareLock);
            Oid eq_op = get_opfamily_member(aidx->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
            RegProcedure eq_proc = get_opcode(eq_op);
            IndexScanDesc ascan = index_beginscan(aw_rel.rel, aidx, aw_rel.snap, NULL, 1, 0);
            size_t array_ids = Min((MaxAllocSize - ARR_OVERHEAD_NONULLS(1)) / sizeof(lp_id), (size_t)LP_PG_SEARCH_ARRAY_CHUNK);
            for (size_t off = 0; off < nu; off += array_ids) {
                CHECK_FOR_INTERRUPTS();
                size_t chunk = Min(array_ids, nu - off);
                ArrayType *wanted = id_array_of(native_id, sorted_u + off, (int)chunk);
                ScanKeyData sk;
                ScanKeyEntryInitialize(&sk, SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                                       aidx->rd_indcollation[0], eq_proc, PointerGetDatum(wanted));
                index_rescan(ascan, &sk, 1, NULL, 0);
                size_t at = 0;
                while (index_getnext_slot(ascan, ForwardScanDirection, aw_rel.old_slot)) {
                    bool nul = false;
                    Datum vc = slot_getattr(aw_rel.old_slot, ac_aff, &nul);
                    if (!nul) {
                        const lp_id *cid = (const lp_id *)DatumGetPointer(vc);
                        while (at < chunk && memcmp(sorted_u[off + at].b, cid->b, 16) < 0) at++;
                        if (at < chunk && lp_id_eq(&sorted_u[off + at], cid))
                            present_aff[off + at] = true;
                    }
                    ExecClearTuple(aw_rel.old_slot);
                }
                pfree(wanted);
            }
            index_endscan(ascan);
            index_close(aidx, NoLock);
        } else {
            lp_idmap *uindex = lp_idmap_sized(sizeof(size_t));
            for (size_t i = 0; i < nu; i++) {
                size_t *p = lp_idmap_get(uindex, &sorted_u[i], NULL);
                *p = i;
            }
            TableScanDesc s = table_beginscan(aw_rel.rel, aw_rel.snap, 0, NULL);
            while (table_scan_getnextslot(s, ForwardScanDirection, aw_rel.old_slot)) {
                CHECK_FOR_INTERRUPTS();
                bool nul = false;
                Datum vc = slot_getattr(aw_rel.old_slot, ac_aff, &nul);
                if (!nul) {
                    size_t *pos = lp_idmap_lookup(uindex, (const lp_id *)DatumGetPointer(vc));
                    if (pos) present_aff[*pos] = true;
                }
                ExecClearTuple(aw_rel.old_slot);
            }
            table_endscan(s);
            lp_idmap_free(uindex);
        }

        bool *aff_assigned = palloc0(sizeof(bool) * (size_t)aw_rel.td->natts);
        aff_assigned[ac_aff - 1] = true;
        for (size_t i = 0; i < nu; i++) {
            if (present_aff[i]) continue;
            CHECK_FOR_INTERRUPTS();
            TupleTableSlot *ins_slot = lp_pg_attr_writer_acquire_insert_slot(&aw_rel);
            ExecClearTuple(ins_slot);
            lp_pg_attr_writer_fill_unset_slot(&aw_rel, ins_slot, aff_assigned);
            ins_slot->tts_values[ac_aff - 1] = PointerGetDatum(&sorted_u[i]);
            ins_slot->tts_isnull[ac_aff - 1] = false;
            ExecStoreVirtualTuple(ins_slot);
            lp_pg_attr_writer_commit_insert_slot(&aw_rel);
        }
        lp_pg_attr_writer_flush_inserts(&aw_rel);
        pfree(aff_assigned);
        lp_pg_attr_writer_close(&aw_rel);
        pfree(present_aff);
        pfree(sorted_u);

        CommandCounterIncrement();
        lp_pg_truncate_rel(delta_oid, InvalidOid);
    }

    lp_vec_free(&incoming);
    return affected;
}

PG_FUNCTION_INFO_V1(laplace_accumulate_series);
Datum laplace_accumulate_series(PG_FUNCTION_ARGS)
{
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_accumulate_series requires distinct UNLOGGED stage tables")));
    PG_RETURN_INT64(lp_pg_attr_accumulate_series_core(PG_GETARG_OID(0), PG_GETARG_OID(1), InvalidOid, "laplace_accumulate_series"));
}
