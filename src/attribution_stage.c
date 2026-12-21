/* Replay verification and stage flush / rewrite / restore / publish kernels
 * (laplace_replay_verify, laplace_stage_flush_claims,
 * laplace_stage_rewrite_witness, laplace_stage_restore_pruned,
 * laplace_stage_publish_attestations). */
#include "attribution_internal.h"

typedef struct {
    lp_standing st;
    bool seen_after;
} ReplayBeforeEntry;

typedef struct {
    lp_idmap *valid_claims;
    MemoryContext old_ctx;
    MemoryContext row_ctx;
} ReplayVerifyMaskCtx;

static void replay_verify_collect_claim(const lp_id *id, Datum path, Datum mask, void *context)
{
    ReplayVerifyMaskCtx *ctx = (ReplayVerifyMaskCtx *)context;
    (void)mask;
    if (!id || path == (Datum)0) return;
    MemoryContextSwitchTo(ctx->row_ctx);
    size_t len = lp_path_len(geo_of(path).p);
    MemoryContextSwitchTo(ctx->old_ctx);
    MemoryContextReset(ctx->row_ctx);
    if (len >= 2) lp_idmap_put(ctx->valid_claims, id, NULL);
}

PG_FUNCTION_INFO_V1(laplace_replay_verify);
Datum laplace_replay_verify(PG_FUNCTION_ARGS)
{
    bool do_apply = (PG_NARGS() > 0 && !PG_ARGISNULL(0)) ? PG_GETARG_BOOL(0) : false;

    Oid path_oid = lp_pg_relation("physicality");
    Oid att_oid = lp_pg_relation("attestation");
    Oid con_oid = lp_pg_relation("consensus");
    lp_pg_attr_require_rel_priv(path_oid, ACL_SELECT);
    lp_pg_attr_require_rel_priv(att_oid, ACL_SELECT);
    lp_pg_attr_require_rel_priv(con_oid, do_apply ? (ACL_SELECT | ACL_INSERT | ACL_UPDATE | ACL_DELETE) : ACL_SELECT);

    if (do_apply) {
        for (int h = 0; h < 16; h++)
            DirectFunctionCall2(pg_advisory_xact_lock_int4, Int32GetDatum(1279348803), Int32GetDatum(h));
    }

    Oid native_id = get_atttype(path_oid, get_attnum(path_oid, "entity"));
    lp_mask claim_bit = lp_pg_kind_mask(LP_KIND_CLAIM);

    lp_idmap *before = lp_idmap_sized(sizeof(ReplayBeforeEntry));
    const Oid *con_parts = NULL;
    int n_con = lp_pg_canonical_partitions("consensus", &con_parts, NULL, NULL, NULL);
    Snapshot snap = GetActiveSnapshot();
    for (int p = 0; p < n_con; p++) {
        CHECK_FOR_INTERRUPTS();
        Relation part = table_open(con_parts[p], AccessShareLock);
        AttrNumber ac = get_attnum(con_parts[p], "claim");
        AttrNumber ar = get_attnum(con_parts[p], "rating");
        AttrNumber ad = get_attnum(con_parts[p], "deviation");
        AttrNumber av = get_attnum(con_parts[p], "volatility");
        AttrNumber am = get_attnum(con_parts[p], "matches");
        TableScanDesc scan = table_beginscan(part, snap, 0, NULL);
        TupleTableSlot *slot = table_slot_create(part, NULL);
        while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
            CHECK_FOR_INTERRUPTS();
            bool nc = false, nr = false, nd = false, nv = false, nm = false;
            Datum dc = slot_getattr(slot, ac, &nc);
            Datum dr = slot_getattr(slot, ar, &nr);
            Datum dd = slot_getattr(slot, ad, &nd);
            Datum dv = slot_getattr(slot, av, &nv);
            Datum dm = slot_getattr(slot, am, &nm);
            if (!nc && !nr && !nd && !nv && !nm) {
                lp_id cid;
                memcpy(cid.b, DatumGetPointer(dc), sizeof(lp_id));
                ReplayBeforeEntry *e = lp_idmap_get(before, &cid, NULL);
                e->st.rating = DatumGetFloat8(dr);
                e->st.deviation = DatumGetFloat8(dd);
                e->st.volatility = DatumGetFloat8(dv);
                int64 m = DatumGetInt64(dm);
                e->st.matches = (uint64_t)(m >= 0 ? m : 0);
                e->seen_after = false;
            }
            ExecClearTuple(slot);
        }
        ExecDropSingleTupleTableSlot(slot);
        table_endscan(scan);
        table_close(part, NoLock);
    }

    lp_idmap *valid_claims = lp_idmap_new();
    MemoryContext old_ctx = CurrentMemoryContext;
    MemoryContext row_ctx = AllocSetContextCreate(old_ctx, "laplace_replay_row", ALLOCSET_DEFAULT_SIZES);
    ReplayVerifyMaskCtx mctx = { valid_claims, old_ctx, row_ctx };
    lp_pg_scan_claims_by_mask(claim_bit, replay_verify_collect_claim, &mctx);
    MemoryContextDelete(row_ctx);

    PgEvaluatedSeries eval = {0};
    if (lp_idmap_count(valid_claims) > 0)
        lp_pg_attr_eval_series_for_claims(InvalidOid, native_id, valid_claims, CurrentMemoryContext, &eval);
    lp_idmap_free(valid_claims);

    int64 identical = 0, different = 0;
    lp_vec(ConsensusWriteItem) write_items = {0};
    for (size_t i = 0; i < eval.count; i++) {
        if (!eval.present[i]) continue;
        ReplayBeforeEntry *b = lp_idmap_lookup(before, &eval.claims[i]);
        if (b) {
            b->seen_after = true;
            if (memcmp(&b->st.rating, &eval.standings[i].rating, sizeof(double)) == 0 &&
                memcmp(&b->st.deviation, &eval.standings[i].deviation, sizeof(double)) == 0 &&
                memcmp(&b->st.volatility, &eval.standings[i].volatility, sizeof(double)) == 0 &&
                b->st.matches == eval.standings[i].matches) {
                identical++;
                continue;
            }
        }
        different++;
        if (do_apply) {
            ConsensusWriteItem witem = {
                .claim = eval.claims[i],
                .standing = eval.standings[i],
                .present = true,
                .partition = InvalidOid,
                .orig_idx = i
            };
            lp_push(&write_items, witem);
        }
    }

    lp_vec(lp_id) delete_claims = {0};
    for (size_t i = 0; i < lp_idmap_count(before); i++) {
        const ReplayBeforeEntry *b = lp_idmap_at(before, i);
        if (!b->seen_after) {
            different++;
            if (do_apply) lp_push(&delete_claims, *lp_idmap_key(before, i));
        }
    }
    lp_idmap_free(before);

    if (do_apply && different > 0) {
        if (delete_claims.n > 0)
            lp_pg_attr_delete_ids_from_partitioned("consensus", "claim", native_id, delete_claims.v, delete_claims.n);
        if (write_items.n > 0)
            lp_pg_attr_write_consensus_items(write_items.v, write_items.n, native_id);
    }

    lp_vec_free(&delete_claims);
    lp_vec_free(&write_items);
    if (eval.claims) pfree(eval.claims);
    if (eval.standings) pfree(eval.standings);
    if (eval.present) pfree(eval.present);

    TupleDesc desc;
    if (get_call_result_type(fcinfo, NULL, &desc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR, (errmsg("laplace_replay_verify requires composite result")));
    Datum vals[3] = {
        Int64GetDatum(identical),
        Int64GetDatum(different),
        BoolGetDatum(do_apply)
    };
    bool nulls[3] = { false, false, false };
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(BlessTupleDesc(desc), vals, nulls)));
}

PG_FUNCTION_INFO_V1(laplace_stage_flush_claims);
Datum laplace_stage_flush_claims(PG_FUNCTION_ARGS)
{
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(2))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_stage_flush_claims requires distinct UNLOGGED stage tables")));
    PG_RETURN_INT64(lp_pg_attr_accumulate_series_core(PG_GETARG_OID(0), PG_GETARG_OID(1), PG_GETARG_OID(2),
                                                      "laplace_stage_flush_claims"));
}

typedef struct {
    AttrNumber aw;
    lp_id witness;
} RewriteWitnessCtx;

static void fill_rewrite_witness_slot(TupleTableSlot *old_s, TupleTableSlot *new_s, void *context)
{
    const RewriteWitnessCtx *c = context;
    ExecClearTuple(new_s);
    int natts = new_s->tts_tupleDescriptor->natts;
    for (int col = 0; col < natts; col++) {
        new_s->tts_values[col] = old_s->tts_values[col];
        new_s->tts_isnull[col] = old_s->tts_isnull[col];
    }
    new_s->tts_values[c->aw - 1] = PointerGetDatum(&c->witness);
    new_s->tts_isnull[c->aw - 1] = false;
    ExecStoreVirtualTuple(new_s);
}

PG_FUNCTION_INFO_V1(laplace_stage_rewrite_witness);
Datum laplace_stage_rewrite_witness(PG_FUNCTION_ARGS)
{
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_stage_rewrite_witness requires an UNLOGGED stage table and witness ID")));

    Oid pending_oid = PG_GETARG_OID(0);
    lp_pg_attr_require_stage_kind(pending_oid, false, "laplace_stage_rewrite_witness requires an UNLOGGED stage table");
    lp_pg_attr_require_rel_priv(pending_oid, ACL_SELECT | ACL_UPDATE);

    Oid physicality = lp_pg_relation("physicality");
    Oid native_id = get_atttype(physicality, get_attnum(physicality, "entity"));
    AttrNumber aw = lp_pg_attr_require_attnum(pending_oid, "witness", native_id, NULL);

    lp_id target;
    memcpy(target.b, DatumGetPointer(PG_GETARG_DATUM(1)), sizeof(lp_id));

    PgRelWriter w;
    lp_pg_attr_writer_open(&w, pending_oid, false);
    lp_vec(ItemPointerData) tids = {0};
    TableScanDesc scan = table_beginscan(w.rel, w.snap, 0, NULL);
    while (table_scan_getnextslot(scan, ForwardScanDirection, w.old_slot)) {
        CHECK_FOR_INTERRUPTS();
        bool nul = false;
        Datum dv = slot_getattr(w.old_slot, aw, &nul);
        if (nul || memcmp(DatumGetPointer(dv), target.b, sizeof(lp_id)) != 0)
            lp_push(&tids, w.old_slot->tts_tid);
        ExecClearTuple(w.old_slot);
    }
    table_endscan(scan);

    int64 updated = 0;
    RewriteWitnessCtx rw_ctx = { .aw = aw, .witness = target };
    for (size_t i = 0; i < tids.n; i++) {
        CHECK_FOR_INTERRUPTS();
        if (lp_pg_attr_writer_update_tid(&w, &tids.v[i], fill_rewrite_witness_slot, &rw_ctx, true))
            updated++;
    }
    lp_vec_free(&tids);
    lp_pg_attr_writer_close(&w);
    if (updated > 0) CommandCounterIncrement();
    PG_RETURN_INT64(updated);
}

typedef struct {
    lp_id id, lineage;
    double trust;
    bool has_lin;
} RestoreWitness;

typedef struct {
    lp_id claim, witness, lineage;
    int64 games, tokens;
    double wins, dep_trust, wit_trust;
    int32 pos;
    bool has_lin, has_pos, has_dep_trust;
    Oid partition;
} RestoreGroup;

static int restore_group_part_cmp(const void *a, const void *b)
{
    const RestoreGroup *x = a, *y = b;
    return (x->partition > y->partition) - (x->partition < y->partition);
}

PG_FUNCTION_INFO_V1(laplace_stage_restore_pruned);
Datum laplace_stage_restore_pruned(PG_FUNCTION_ARGS)
{
    if (PG_ARGISNULL(0)) PG_RETURN_INT64(0);
    int nfiles = 0;
    lp_id *file_ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &nfiles);
    if (!nfiles) { pfree(file_ids); PG_RETURN_INT64(0); }

    if (PG_ARGISNULL(1) || PG_ARGISNULL(2)) {
        pfree(file_ids);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_stage_restore_pruned requires distinct UNLOGGED stage tables")));
    }
    Oid wit_oid = PG_GETARG_OID(1);
    Oid delta_oid = PG_GETARG_OID(2);
    if (wit_oid == delta_oid) {
        pfree(file_ids);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_stage_restore_pruned requires distinct UNLOGGED stage tables")));
    }
    lp_pg_attr_require_stage_kind(wit_oid, true, "laplace_stage_restore_pruned requires UNLOGGED stage tables");
    lp_pg_attr_require_stage_kind_ex(delta_oid, false, true, "laplace_stage_restore_pruned requires UNLOGGED stage tables");
    lp_pg_attr_require_rel_priv(wit_oid, ACL_SELECT);
    lp_pg_attr_require_rel_priv(delta_oid, ACL_SELECT | ACL_INSERT);

    bool has_single = (PG_NARGS() > 3 && !PG_ARGISNULL(3));
    lp_id single_wit = {0};
    if (has_single) memcpy(single_wit.b, DatumGetPointer(PG_GETARG_DATUM(3)), sizeof(lp_id));

    Oid physicality = lp_pg_relation("physicality");
    Oid native_id = get_atttype(physicality, get_attnum(physicality, "entity"));

    lp_idmap *wmap = lp_idmap_sized(sizeof(RestoreWitness));
    lp_vec(RestoreWitness) wlist = {0};
    Relation wrel = table_open(wit_oid, AccessShareLock);
    AttrNumber w_id = lp_pg_attr_require_attnum(wit_oid, "id", native_id, NULL);
    AttrNumber w_lin = lp_pg_attr_require_attnum(wit_oid, "lineage", native_id, NULL);
    AttrNumber w_tr = lp_pg_attr_require_attnum(wit_oid, "trust", InvalidOid, NULL);
    Oid tw_tr = get_atttype(wit_oid, w_tr);
    Snapshot snap = GetActiveSnapshot();
    TableScanDesc wscan = table_beginscan(wrel, snap, 0, NULL);
    TupleTableSlot *wslot = table_slot_create(wrel, NULL);
    while (table_scan_getnextslot(wscan, ForwardScanDirection, wslot)) {
        CHECK_FOR_INTERRUPTS();
        bool ni = false, nl = false, nt = false;
        RestoreWitness rw = {0};
        Datum di = slot_getattr(wslot, w_id, &ni);
        if (ni) ereport(ERROR, (errcode(ERRCODE_NOT_NULL_VIOLATION), errmsg("null value in column \"id\"")));
        memcpy(rw.id.b, DatumGetPointer(di), sizeof(lp_id));
        Datum dl = slot_getattr(wslot, w_lin, &nl);
        rw.has_lin = !nl;
        if (!nl) memcpy(rw.lineage.b, DatumGetPointer(dl), sizeof(lp_id));
        rw.trust = lp_pg_attr_read_float8_slot(wslot, w_tr, tw_tr, &nt);
        if (nt) ereport(ERROR, (errcode(ERRCODE_NOT_NULL_VIOLATION), errmsg("null value in column \"trust\"")));
        RestoreWitness *entry = lp_idmap_get(wmap, &rw.id, NULL);
        *entry = rw;
        lp_push(&wlist, rw);
        ExecClearTuple(wslot);
    }
    ExecDropSingleTupleTableSlot(wslot);
    table_endscan(wscan);
    table_close(wrel, NoLock);

    PgContainedSeriesRows rows = {0};
    lp_pg_contained_series(file_ids, nfiles, &rows);
    pfree(file_ids);

    lp_vec(RestoreGroup) groups = {0};
    if (rows.n > 0 && wlist.n > 0) {
        if (has_single) {
            lp_strmap *gmap = lp_strmap_sized(sizeof(size_t));
            for (size_t i = 0; i < rows.n; i++) {
                const PgContainedSeriesRow *c = &rows.v[i];
                if (!isfinite(c->games) || c->games <= 0) continue;
                int64 cg = (int64)llround(c->games);
                int64 ct = (int64)llround(c->tokens);
                for (size_t wi = 0; wi < wlist.n; wi++) {
                    const RestoreWitness *w = &wlist.v[wi];
                    bool has_lin = c->has_dependence ? true : w->has_lin;
                    lp_id lin = c->has_dependence ? c->dependence_root : w->lineage;
                    uint8_t key[41];
                    memcpy(key, c->claim.b, 16);
                    key[16] = has_lin ? 1 : 0;
                    if (has_lin) memcpy(key + 17, lin.b, 16);
                    else memset(key + 17, 0, 16);
                    memcpy(key + 33, &w->trust, sizeof(double));

                    bool fresh = false;
                    size_t *idxp = lp_strmap_get(gmap, key, sizeof key, &fresh);
                    if (fresh) {
                        *idxp = groups.n;
                        RestoreGroup g = {
                            .claim = c->claim,
                            .witness = single_wit,
                            .lineage = lin,
                            .has_lin = has_lin,
                            .games = cg,
                            .tokens = ct,
                            .wins = c->score,
                            .wit_trust = w->trust,
                            .pos = c->position > 0 ? c->position : 0,
                            .has_pos = (c->position > 0),
                            .has_dep_trust = c->has_dependence,
                            .dep_trust = c->has_dependence ? c->dependence_trust : 0.0
                        };
                        lp_push(&groups, g);
                    } else {
                        RestoreGroup *g = &groups.v[*idxp];
                        g->games += cg;
                        g->tokens += ct;
                        g->wins += c->score;
                        if (c->position > 0 && (!g->has_pos || c->position < g->pos)) {
                            g->has_pos = true;
                            g->pos = c->position;
                        }
                        if (c->has_dependence) {
                            if (!g->has_dep_trust || c->dependence_trust > g->dep_trust) {
                                g->has_dep_trust = true;
                                g->dep_trust = c->dependence_trust;
                            }
                        }
                    }
                }
            }
            lp_strmap_free(gmap);
        } else {
            for (size_t i = 0; i < rows.n; i++) {
                const PgContainedSeriesRow *c = &rows.v[i];
                if (!isfinite(c->games) || c->games <= 0) continue;
                const RestoreWitness *w = lp_idmap_lookup(wmap, &c->trunk);
                if (!w) continue;
                int64 cg = (int64)llround(c->games);
                int64 ct = (int64)llround(c->tokens);
                RestoreGroup g = {
                    .claim = c->claim,
                    .witness = c->trunk,
                    .lineage = c->has_dependence ? c->dependence_root : w->lineage,
                    .has_lin = c->has_dependence ? true : w->has_lin,
                    .games = cg,
                    .tokens = Max(ct, cg),
                    .wins = c->score,
                    .wit_trust = w->trust,
                    .dep_trust = c->dependence_trust,
                    .has_dep_trust = c->has_dependence,
                    .pos = c->position > 0 ? c->position : 0,
                    .has_pos = (c->position > 0)
                };
                lp_push(&groups, g);
            }
        }
    }
    lp_vec_free(&rows);
    lp_vec_free(&wlist);
    lp_idmap_free(wmap);

    int64 inserted = 0;
    if (groups.n > 0) {
        Relation target_rel = table_open(delta_oid, AccessShareLock);
        bool is_part = (target_rel->rd_rel->relkind == RELKIND_PARTITIONED_TABLE);
        if (is_part) {
            PartitionKey pkey = RelationGetPartitionKey(target_rel);
            PartitionDesc pdesc = pkey ? RelationGetPartitionDesc(target_rel, true) : NULL;
            for (size_t i = 0; i < groups.n; i++)
                groups.v[i].partition = lp_pg_enrichment_partition(delta_oid, pkey, pdesc, PointerGetDatum(&groups.v[i].claim));
            lp_sort(groups.v, groups.n, sizeof(*groups.v), restore_group_part_cmp);
        } else {
            for (size_t i = 0; i < groups.n; i++) groups.v[i].partition = delta_oid;
        }
        table_close(target_rel, NoLock);

        for (size_t begin = 0; begin < groups.n;) {
            size_t end = begin + 1;
            while (end < groups.n && groups.v[end].partition == groups.v[begin].partition) end++;
            Oid part_oid = groups.v[begin].partition;
            PgRelWriter dw;
            lp_pg_attr_writer_open(&dw, part_oid, true);
            AttrNumber ac = lp_pg_attr_require_attnum(part_oid, "claim", native_id, NULL);
            AttrNumber aw = lp_pg_attr_require_attnum(part_oid, "witness", native_id, NULL);
            AttrNumber al = lp_pg_attr_require_attnum(part_oid, "lineage", native_id, NULL);
            AttrNumber ag = lp_pg_attr_require_attnum(part_oid, "games", INT8OID, NULL);
            AttrNumber atok = lp_pg_attr_require_attnum(part_oid, "tokens", INT8OID, NULL);
            AttrNumber ascore = lp_pg_attr_require_attnum(part_oid, "score", FLOAT8OID, NULL);
            AttrNumber apos = lp_pg_attr_require_attnum(part_oid, "position", INT4OID, NULL);
            AttrNumber atrust = lp_pg_attr_require_attnum(part_oid, "trust", FLOAT8OID, NULL);
            AttrNumber awins = lp_pg_attr_require_attnum(part_oid, "wins", FLOAT8OID, NULL);

            bool *assigned = palloc0(sizeof(bool) * (size_t)dw.td->natts);
            assigned[ac - 1] = assigned[aw - 1] = assigned[al - 1] = assigned[ag - 1] = true;
            assigned[atok - 1] = assigned[ascore - 1] = assigned[apos - 1] = assigned[atrust - 1] = assigned[awins - 1] = true;

            for (size_t i = begin; i < end; i++) {
                CHECK_FOR_INTERRUPTS();
                const RestoreGroup *g = &groups.v[i];
                if (g->games <= 0) continue;
                int64 tokens = Max(g->tokens, g->games);
                double score = fmin(1.0, fmax(0.0, g->wins / (double)g->games));
                double trust = g->has_dep_trust ? g->dep_trust : g->wit_trust;

                TupleTableSlot *ins_slot = lp_pg_attr_writer_acquire_insert_slot(&dw);
                ExecClearTuple(ins_slot);
                lp_pg_attr_writer_fill_unset_slot(&dw, ins_slot, assigned);
                ins_slot->tts_values[ac - 1] = PointerGetDatum(&g->claim); ins_slot->tts_isnull[ac - 1] = false;
                ins_slot->tts_values[aw - 1] = PointerGetDatum(&g->witness); ins_slot->tts_isnull[aw - 1] = false;
                ins_slot->tts_values[al - 1] = g->has_lin ? PointerGetDatum(&g->lineage) : (Datum)0;
                ins_slot->tts_isnull[al - 1] = !g->has_lin;
                ins_slot->tts_values[ag - 1] = Int64GetDatum(g->games); ins_slot->tts_isnull[ag - 1] = false;
                ins_slot->tts_values[atok - 1] = Int64GetDatum(tokens); ins_slot->tts_isnull[atok - 1] = false;
                ins_slot->tts_values[ascore - 1] = Float8GetDatum(score); ins_slot->tts_isnull[ascore - 1] = false;
                ins_slot->tts_values[apos - 1] = g->has_pos ? Int32GetDatum(g->pos) : (Datum)0;
                ins_slot->tts_isnull[apos - 1] = !g->has_pos;
                ins_slot->tts_values[atrust - 1] = Float8GetDatum(trust); ins_slot->tts_isnull[atrust - 1] = false;
                ins_slot->tts_values[awins - 1] = Float8GetDatum(g->wins); ins_slot->tts_isnull[awins - 1] = false;
                ExecStoreVirtualTuple(ins_slot);
                lp_pg_attr_writer_commit_insert_slot(&dw);
                inserted++;
            }
            lp_pg_attr_writer_flush_inserts(&dw);
            pfree(assigned);
            lp_pg_attr_writer_close(&dw);
            begin = end;
        }
    }
    lp_vec_free(&groups);
    if (inserted > 0) CommandCounterIncrement();
    PG_RETURN_INT64(inserted);
}

static int publish_attest_cmp(const void *a, const void *b)
{
    const MeasureAttestItem *x = a, *y = b;
    int c = (x->partition > y->partition) - (x->partition < y->partition);
    if (c) return c;
    c = lp_id_cmp(&x->claim, &y->claim);
    if (c) return c;
    c = lp_id_cmp(&x->witness, &y->witness);
    if (c) return c;
    if (x->has_lin != y->has_lin) return (int)x->has_lin - (int)y->has_lin;
    return x->has_lin ? lp_id_cmp(&x->lineage, &y->lineage) : 0;
}

static void fold_publish_attest_items(MeasureAttestItemVec *items)
{
    if (items->n <= 1) return;
    lp_sort(items->v, items->n, sizeof(*items->v), publish_attest_cmp);
    size_t keep = 0;
    for (size_t i = 0; i < items->n; i++) {
        if (keep > 0 && items->v[keep - 1].partition == items->v[i].partition
            && lp_id_eq(&items->v[keep - 1].claim, &items->v[i].claim)
            && lp_id_eq(&items->v[keep - 1].witness, &items->v[i].witness)
            && items->v[keep - 1].has_lin == items->v[i].has_lin
            && (!items->v[i].has_lin || lp_id_eq(&items->v[keep - 1].lineage, &items->v[i].lineage))) {
            MeasureAttestItem *dst = &items->v[keep - 1];
            const MeasureAttestItem *src = &items->v[i];
            if (dst->claim_tier != src->claim_tier) dst->claim_tier = 0;
            int64 total_games = dst->games + src->games;
            double dst_wins = dst->has_wins ? dst->wins : dst->score * (double)dst->games;
            double src_wins = src->has_wins ? src->wins : src->score * (double)src->games;
            double total_wins = dst_wins + src_wins;
            dst->games = total_games;
            dst->tokens += src->tokens;
            dst->wins = total_wins;
            dst->has_wins = (dst->has_wins && src->has_wins);
            dst->score = total_games > 0 ? fmin(1.0, fmax(0.0, total_wins / (double)total_games)) : 0.0;
            if (src->has_pos && (!dst->has_pos || src->pos < dst->pos)) { dst->pos = src->pos; dst->has_pos = true; }
            if (src->has_trust) {
                dst->trust = dst->has_trust ? fmax(dst->trust, src->trust) : src->trust;
                dst->has_trust = true;
            }
        } else {
            items->v[keep++] = items->v[i];
        }
    }
    items->n = keep;
}

/* Disjoint half-open ranges are independent. A claim's entire series
 * belongs to exactly one transaction, including repeated observations. */
typedef struct {
    const lp_id *lo, *hi;
    int64 rows;
} PublishRange;

static IndexScanDesc pending_range_scan(Relation rel, AttrNumber claim, Oid native_id,
                                        Snapshot snap, const PublishRange *range, Relation *index)
{
    Oid oid = lp_pg_attr_find_claim_btree_index(rel, claim);
    if (!OidIsValid(oid))
        ereport(ERROR, (errmsg("range publication requires the stage claim index")));
    Relation idx = *index = index_open(oid, AccessShareLock);
    ScanKeyData keys[2];
    int nkeys = 0;
    for (int side = 0; side < 2; side++) {
        const lp_id *bound = side ? range->hi : range->lo;
        if (!bound) continue;
        StrategyNumber strategy = side ? BTLessStrategyNumber : BTGreaterEqualStrategyNumber;
        Oid op = get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, strategy);
        ScanKeyEntryInitialize(&keys[nkeys], 0, 1, strategy, native_id,
                               idx->rd_indcollation[0], get_opcode(op), PointerGetDatum(bound));
        nkeys++;
    }
    IndexScanDesc scan = index_beginscan(rel, idx, snap, NULL, nkeys, 0);
    index_rescan(scan, keys, nkeys, NULL, 0);
    return scan;
}

static void scan_pending_leaf(Oid scan_oid, Oid native_id, Oid att_oid, PartitionKey att_pkey, PartitionDesc att_pdesc,
                              Snapshot snap, uint16_t bucket_mask, uint16_t sub_mask,
                              bool has_wit_override, const lp_id *wit_override,
                              MeasureAttestItemVec *items, size_t *fold_threshold, PublishRange *range)
{
    Relation rel = table_open(scan_oid, AccessShareLock);
    if (rel->rd_rel->relkind != RELKIND_RELATION || rel->rd_rel->relpersistence != RELPERSISTENCE_UNLOGGED) {
        table_close(rel, NoLock);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_stage_publish_attestations requires UNLOGGED pending leaf partitions")));
    }
    AttrNumber pc = lp_pg_attr_require_attnum(scan_oid, "claim", native_id, NULL);
    AttrNumber pw = lp_pg_attr_require_attnum(scan_oid, "witness", native_id, NULL);
    AttrNumber pl = lp_pg_attr_require_attnum(scan_oid, "lineage", native_id, NULL);
    AttrNumber pg_col = lp_pg_attr_require_attnum(scan_oid, "games", InvalidOid, NULL);
    AttrNumber ptok = lp_pg_attr_require_attnum(scan_oid, "tokens", InvalidOid, NULL);
    AttrNumber pscore = lp_pg_attr_require_attnum(scan_oid, "score", InvalidOid, NULL);
    AttrNumber ppos = lp_pg_attr_require_attnum(scan_oid, "position", INT4OID, NULL);
    AttrNumber ptrust = lp_pg_attr_require_attnum(scan_oid, "trust", InvalidOid, NULL);
    AttrNumber pwins = get_attnum(scan_oid, "wins");
    AttrNumber ptier = get_attnum(scan_oid, "claim_tier");
    if (ptier != InvalidAttrNumber && get_atttype(scan_oid, ptier) != INT2OID)
        ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH), errmsg("pending claim_tier must be smallint")));
    Oid tg = get_atttype(scan_oid, pg_col);
    Oid ttok = get_atttype(scan_oid, ptok);
    Oid tscore = get_atttype(scan_oid, pscore);
    Oid ttrust = get_atttype(scan_oid, ptrust);
    Oid twins = (pwins != InvalidAttrNumber) ? get_atttype(scan_oid, pwins) : InvalidOid;

    Relation idx = NULL;
    IndexScanDesc ordered = range && (range->lo || range->hi)
        ? pending_range_scan(rel, pc, native_id, snap, range, &idx) : NULL;
    TableScanDesc pscan = ordered ? NULL : table_beginscan(rel, snap, 0, NULL);
    TupleTableSlot *pslot = table_slot_create(rel, NULL);
    while (ordered ? index_getnext_slot(ordered, ForwardScanDirection, pslot)
                   : table_scan_getnextslot(pscan, ForwardScanDirection, pslot)) {
        CHECK_FOR_INTERRUPTS();
        bool nc = false, nw = false, nl = false, ng = false, nt = false, ns = false, np = false, ntr = false;
        MeasureAttestItem m = {0};
        Datum v = slot_getattr(pslot, pc, &nc);
        if (nc) lp_pg_attr_series_invalid();
        memcpy(m.claim.b, DatumGetPointer(v), sizeof(lp_id));
        if (!((bucket_mask >> (m.claim.b[0] >> 4)) & 1u)) { ExecClearTuple(pslot); continue; }
        if (sub_mask != 0xFFFFu && !((sub_mask >> (m.claim.b[0] & 0x0Fu)) & 1u)) { ExecClearTuple(pslot); continue; }
        if (range) range->rows++;
        if (ptier != InvalidAttrNumber) {
            bool missing = false;
            Datum value = slot_getattr(pslot, ptier, &missing);
            if (!missing) {
                int16 tier = DatumGetInt16(value);
                if (tier < 1 || tier > 255) lp_pg_attr_series_invalid();
                m.claim_tier = (uint8)tier;
            }
        }
        if (has_wit_override) {
            m.witness = *wit_override;
        } else {
            v = slot_getattr(pslot, pw, &nw);
            if (nw) lp_pg_attr_series_invalid();
            memcpy(m.witness.b, DatumGetPointer(v), sizeof(lp_id));
        }
        v = slot_getattr(pslot, pl, &nl);
        m.has_lin = !nl;
        if (!nl) memcpy(m.lineage.b, DatumGetPointer(v), sizeof(lp_id));
        m.games = lp_pg_attr_read_int64_slot(pslot, pg_col, tg, &ng);
        if (ng || m.games <= 0) lp_pg_attr_series_invalid();
        m.tokens = lp_pg_attr_read_int64_slot(pslot, ptok, ttok, &nt);
        if (nt) lp_pg_attr_series_invalid();
        m.tokens = Max(m.tokens, m.games);
        m.score = lp_pg_attr_read_float8_slot(pslot, pscore, tscore, &ns);
        if (ns) lp_pg_attr_series_invalid();
        if (pwins != InvalidAttrNumber) {
            bool nwi = false;
            double wv = lp_pg_attr_read_float8_slot(pslot, pwins, twins, &nwi);
            if (!nwi) { m.wins = wv; m.has_wins = true; }
        }
        v = slot_getattr(pslot, ppos, &np);
        m.has_pos = !np;
        if (!np) m.pos = DatumGetInt32(v);
        m.trust = lp_pg_attr_read_float8_slot(pslot, ptrust, ttrust, &ntr);
        if (ntr) lp_pg_attr_series_invalid();
        m.has_trust = true;
        m.partition = lp_pg_enrichment_partition(att_oid, att_pkey, att_pdesc, PointerGetDatum(&m.claim));
        lp_push(items, m);
        if (items->n >= *fold_threshold) {
            fold_publish_attest_items(items);
            size_t next_thresh = items->n + 262144u;
            if (next_thresh < 524288u) next_thresh = 524288u;
            *fold_threshold = next_thresh;
        }
        ExecClearTuple(pslot);
    }
    ExecDropSingleTupleTableSlot(pslot);
    if (ordered) {
        index_endscan(ordered);
        index_close(idx, NoLock);
    } else table_endscan(pscan);
    table_close(rel, NoLock);
}

PG_FUNCTION_INFO_V1(laplace_stage_publish_attestations);
Datum laplace_stage_publish_attestations(PG_FUNCTION_ARGS)
{
    if (PG_ARGISNULL(0))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_stage_publish_attestations requires an UNLOGGED pending stage table")));
    Oid pending_oid = PG_GETARG_OID(0);
    lp_pg_attr_require_stage_kind_ex(pending_oid, false, true, "laplace_stage_publish_attestations requires an UNLOGGED pending stage table");
    lp_pg_attr_require_rel_priv(pending_oid, ACL_SELECT);

    Oid affected_oid = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_OID(1) : InvalidOid;
    bool derive_affected = (OidIsValid(affected_oid) && affected_oid == pending_oid);
    if (OidIsValid(affected_oid) && !derive_affected) {
        lp_pg_attr_require_stage_kind(affected_oid, true, "laplace_stage_publish_attestations requires an UNLOGGED affected stage table");
        lp_pg_attr_require_rel_priv(affected_oid, ACL_SELECT);
    }

    bool has_wit_override = (PG_NARGS() > 4 && !PG_ARGISNULL(4));
    lp_id wit_override = {0};
    if (has_wit_override) memcpy(wit_override.b, DatumGetPointer(PG_GETARG_DATUM(4)), sizeof(lp_id));

    Oid att_oid = lp_pg_relation("attestation");
    lp_pg_attr_require_rel_priv(att_oid, ACL_SELECT | ACL_INSERT | ACL_UPDATE);
    Oid native_id = get_atttype(att_oid, get_attnum(att_oid, "claim"));

    Relation pending_rel = table_open(pending_oid, AccessShareLock);
    bool pending_partitioned = (pending_rel->rd_rel->relkind == RELKIND_PARTITIONED_TABLE);

    Relation att_parent = table_open(att_oid, AccessShareLock);
    PartitionKey pkey = RelationGetPartitionKey(att_parent);
    PartitionDesc pdesc = pkey ? RelationGetPartitionDesc(att_parent, true) : NULL;

    uint16_t bucket_mask = 0xFFFFu;
    if (PG_NARGS() > 3 && !PG_ARGISNULL(3)) {
        int32 raw_mask = PG_GETARG_INT32(3);
        if (raw_mask < 0 || raw_mask > 0xFFFF)
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("laplace_stage_publish_attestations: bucket_mask must be in 0..65535")));
        bucket_mask = (uint16_t)raw_mask;
    }

    uint16_t sub_mask = 0xFFFFu;
    if (PG_NARGS() == 6 && !PG_ARGISNULL(5)) {
        int32 raw_sub = PG_GETARG_INT32(5);
        if (raw_sub < 0 || raw_sub > 0xFFFF)
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("laplace_stage_publish_attestations: sub_mask must be in 0..65535")));
        sub_mask = (uint16_t)raw_sub;
    }

    PublishRange range = {0};
    bool ranged = PG_NARGS() == 7;
    if (ranged) {
        if (get_fn_expr_argtype(fcinfo->flinfo, 6) != native_id)
            ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH),
                            errmsg("claim range requires two blake3 bounds")));
        if (pending_partitioned || (OidIsValid(affected_oid) && !derive_affected))
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("range publication requires one pending leaf and derived or null affected claims")));
        if (!PG_ARGISNULL(5)) range.lo = (const lp_id *)PG_GETARG_POINTER(5);
        if (!PG_ARGISNULL(6)) range.hi = (const lp_id *)PG_GETARG_POINTER(6);
        if (range.lo && range.hi && memcmp(range.lo, range.hi, sizeof(lp_id)) >= 0)
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("claim range must be increasing")));
    }
    MeasureAttestItemVec items = {0};
    size_t fold_threshold = 524288u;
    Snapshot snap = GetActiveSnapshot();
    if (bucket_mask != 0 && sub_mask != 0) {
        if (pending_partitioned) {
            PartitionKey ppkey = RelationGetPartitionKey(pending_rel);
            PartitionDesc ppdesc = ppkey ? RelationGetPartitionDesc(pending_rel, true) : NULL;
            Oid targets[16];
            int nt = 0;
            if (ppdesc && ppdesc->nparts > 0) {
                for (int b = 0; b < 16; b++) {
                    if (!((bucket_mask >> b) & 1u)) continue;
                    lp_id probe = {{0}};
                    probe.b[0] = (uint8_t)(b << 4);
                    Oid part = lp_pg_enrichment_partition(pending_oid, ppkey, ppdesc, PointerGetDatum(&probe));
                    if (!OidIsValid(part)) continue;
                    bool dup = false;
                    for (int k = 0; k < nt; k++) if (targets[k] == part) { dup = true; break; }
                    if (!dup && nt < 16) targets[nt++] = part;
                }
            }
            for (int k = 0; k < nt; k++)
                scan_pending_leaf(targets[k], native_id, att_oid, pkey, pdesc, snap,
                                  bucket_mask, sub_mask, has_wit_override, &wit_override, &items, &fold_threshold, NULL);
        } else {
            scan_pending_leaf(pending_oid, native_id, att_oid, pkey, pdesc, snap,
                              bucket_mask, sub_mask, has_wit_override, &wit_override, &items, &fold_threshold, ranged ? &range : NULL);
        }
    }
    table_close(pending_rel, NoLock);
    table_close(att_parent, NoLock);

    const Oid *parts = NULL, *pks = NULL;
    int nparts = lp_pg_canonical_partitions("attestation", &parts, &pks, NULL, NULL);

    lp_idmap *new_wmap = NULL;
    if (PG_NARGS() > 2 && !PG_ARGISNULL(2)) {
        int nw = 0;
        lp_id *wids = ids_of(PG_GETARG_ARRAYTYPE_P(2), &nw);
        if (nw > 0) {
            new_wmap = lp_idmap_new();
            for (int i = 0; i < nw; i++) lp_idmap_put(new_wmap, &wids[i], NULL);
        }
        pfree(wids);
    }

    int64 admitted = 0;
    if (items.n > 0) {
        /* Resolve witness self-registrations and strip redundant witness-level (lineage, trust)
         * from normal testimony rows; dependence-class overrides retain explicit (lineage, trust). */
        lp_idmap *item_wits = lp_idmap_new();
        for (size_t i = 0; i < items.n; i++) lp_idmap_put(item_wits, &items.v[i].witness, NULL);
        lp_idmap *reg_map = lp_idmap_sized(sizeof(PgSeriesWitness));
        lp_pg_lookup_witnesses(lp_idmap_keys(item_wits), lp_idmap_count(item_wits), true, lp_pg_witness_metadata, reg_map);

        lp_vec(WitnessRegItem) to_reg = {0};
        lp_idmap *inferred = lp_idmap_sized(sizeof(WitnessRegItem));
        lp_idmap *fresh_wits = lp_idmap_new();
        for (size_t i = 0; i < items.n; i++) {
            const MeasureAttestItem *m = &items.v[i];
            if (lp_idmap_find(reg_map, &m->witness) >= 0) continue;
            lp_idmap_put(fresh_wits, &m->witness, NULL);
            bool fresh = false;
            WitnessRegItem *inf = lp_idmap_get(inferred, &m->witness, &fresh);
            if (fresh || (inf->has_lin && !m->has_lin)) {
                *inf = (WitnessRegItem){
                    .id = m->witness,
                    .lineage = m->lineage,
                    .trust = m->trust,
                    .has_lin = m->has_lin
                };
            }
        }
        for (size_t i = 0; i < lp_idmap_count(inferred); i++) {
            const WitnessRegItem *inf = lp_idmap_at(inferred, i);
            PgSeriesWitness *rw = lp_idmap_get(reg_map, &inf->id, NULL);
            *rw = (PgSeriesWitness){
                .trust = inf->trust,
                .lineage = inf->lineage,
                .has_lineage = inf->has_lin ? 1 : 0
            };
            if ((bucket_mask == 0xFFFFu || ((bucket_mask >> (inf->id.b[0] >> 4)) & 1u))
                && (sub_mask == 0xFFFFu || ((sub_mask >> (inf->id.b[0] & 0x0Fu)) & 1u)))
                lp_push(&to_reg, *inf);
        }
        if (to_reg.n > 0) lp_pg_attr_upsert_witness_registrations(to_reg.v, to_reg.n, native_id);
        lp_vec_free(&to_reg);
        lp_idmap_free(inferred);
        lp_idmap_free(item_wits);

        for (size_t i = 0; i < items.n; i++) {
            MeasureAttestItem *m = &items.v[i];
            const PgSeriesWitness *rw = lp_idmap_lookup(reg_map, &m->witness);
            if (rw && m->has_lin == (rw->has_lineage != 0)
                && (!m->has_lin || lp_id_eq(&m->lineage, &rw->lineage))
                && m->trust == rw->trust) {
                m->has_lin = false;
                m->has_trust = false;
            }
        }
        lp_idmap_free(reg_map);

        fold_publish_attest_items(&items);

        /* Count distinct (witness, claim) admitted for new witnesses directly from sorted items. */
        if (new_wmap && lp_idmap_count(new_wmap) > 0) {
            for (size_t i = 0; i < items.n; i++) {
                if (lp_idmap_find(new_wmap, &items.v[i].witness) < 0) continue;
                if (i == 0
                    || !lp_id_eq(&items.v[i - 1].claim, &items.v[i].claim)
                    || !lp_id_eq(&items.v[i - 1].witness, &items.v[i].witness))
                    admitted++;
            }
        }

        size_t array_ids = Min((MaxAllocSize - ARR_OVERHEAD_NONULLS(1)) / sizeof(lp_id), (size_t)LP_PG_SEARCH_ARRAY_CHUNK);
        for (size_t begin = 0; begin < items.n;) {
            CHECK_FOR_INTERRUPTS();
            size_t end = begin + 1;
            while (end < items.n && items.v[end].partition == items.v[begin].partition) end++;

            Oid partOid = items.v[begin].partition;
            PgRelWriter w;
            lp_pg_attr_writer_open(&w, partOid, false);
            Oid pkOid = InvalidOid;
            for (int p = 0; p < nparts; p++) if (parts[p] == partOid) { pkOid = pks[p]; break; }
            if (!OidIsValid(pkOid)) pkOid = RelationGetPrimaryKeyIndex(w.rel, false);
            if (!OidIsValid(pkOid)) ereport(ERROR, (errmsg("Native attestation: partition has no primary index")));

            AttrNumber ac = get_attnum(partOid, "claim");
            AttrNumber aw = get_attnum(partOid, "witness");
            AttrNumber al = get_attnum(partOid, "lineage");
            AttrNumber ag = get_attnum(partOid, "games");
            AttrNumber atok = get_attnum(partOid, "tokens");
            AttrNumber ascore = get_attnum(partOid, "score");
            AttrNumber apos = get_attnum(partOid, "position");
            AttrNumber atrust = get_attnum(partOid, "trust");

            lp_vec(lp_id) probe_claims = {0};
            lp_id single_w = {0};
            bool has_single_w = false, multi_w = false;
            for (size_t i = begin; i < end; i++) {
                if (lp_idmap_find(fresh_wits, &items.v[i].witness) >= 0) continue;
                if (!has_single_w) { single_w = items.v[i].witness; has_single_w = true; }
                else if (!multi_w && !lp_id_eq(&single_w, &items.v[i].witness)) multi_w = true;
                if (!probe_claims.n || !lp_id_eq(&probe_claims.v[probe_claims.n - 1], &items.v[i].claim))
                    lp_push(&probe_claims, items.v[i].claim);
            }
            if (probe_claims.n > 0) {
                /* A whole leaf for one named reading can be compared in
                 * witness order. Subranges must use claim keys to avoid
                 * reading that same witness once for every interval. */
                bool whole = ranged && !range.lo && !range.hi && has_wit_override &&
                    has_single_w && !multi_w && lp_id_eq(&wit_override, &single_w);
                Relation idx = whole ? lp_pg_testimony_index(w.rel, aw, ag) : NULL;
                bool by_witness = idx != NULL;
                if (!idx) idx = index_open(pkOid, AccessShareLock);
                Oid eq_op = get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
                RegProcedure eq_proc = get_opcode(eq_op);
                bool use_witness_key = (!by_witness && has_single_w && !multi_w && idx->rd_index &&
                                        idx->rd_index->indnkeyatts >= 2 &&
                                        idx->rd_index->indkey.values[0] == ac &&
                                        idx->rd_index->indkey.values[1] == aw);
                int nkeys = use_witness_key ? 2 : 1;
                Oid weq_op = use_witness_key ? get_opfamily_member(idx->rd_opfamily[1], native_id, native_id, BTEqualStrategyNumber) : InvalidOid;
                RegProcedure weq_proc = use_witness_key ? get_opcode(weq_op) : InvalidOid;
                IndexScanDesc iscan = index_beginscan(w.rel, idx, w.snap, NULL, nkeys, 0);
                size_t stride = by_witness ? probe_claims.n : array_ids;
                for (size_t off = 0; off < probe_claims.n; off += stride) {
                    CHECK_FOR_INTERRUPTS();
                    ArrayType *wanted = NULL;
                    ScanKeyData sk[2];
                    if (by_witness) {
                        ScanKeyEntryInitialize(&sk[0], 0, 1, BTEqualStrategyNumber, native_id,
                                               idx->rd_indcollation[0], eq_proc, PointerGetDatum(&single_w));
                    } else {
                        size_t chunk = Min(array_ids, probe_claims.n - off);
                        wanted = id_array_of(native_id, probe_claims.v + off, (int)chunk);
                        ScanKeyEntryInitialize(&sk[0], SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                                               idx->rd_indcollation[0], eq_proc, PointerGetDatum(wanted));
                    }
                    if (use_witness_key) {
                        ScanKeyEntryInitialize(&sk[1], 0, 2, BTEqualStrategyNumber, native_id,
                                               idx->rd_indcollation[1], weq_proc, PointerGetDatum(&single_w));
                    }
                    index_rescan(iscan, sk, nkeys, NULL, 0);
                    while (index_getnext_slot(iscan, ForwardScanDirection, w.old_slot)) {
                        CHECK_FOR_INTERRUPTS();
                        bool mc = false, mw = false, ml = false;
                        Datum vc = slot_getattr(w.old_slot, ac, &mc);
                        Datum vw = slot_getattr(w.old_slot, aw, &mw);
                        Datum vl = slot_getattr(w.old_slot, al, &ml);
                        if (!mc && !mw) {
                            MeasureAttestItem key_item = {
                                .partition = partOid,
                                .claim = *(const lp_id *)DatumGetPointer(vc),
                                .witness = *(const lp_id *)DatumGetPointer(vw),
                                .has_lin = !ml
                            };
                            if (!ml) key_item.lineage = *(const lp_id *)DatumGetPointer(vl);
                            MeasureAttestItem *hit = bsearch(&key_item, items.v + begin, end - begin,
                                                             sizeof(*items.v), publish_attest_cmp);
                            if (hit) {
                                hit->tid = w.old_slot->tts_tid;
                                hit->found = true;
                                MeasureFillCtx proposed = {hit, ac, aw, al, ag, atok, ascore, apos, atrust, false};
                                hit->unchanged = lp_pg_attr_row_matches(&w, lp_pg_attr_fill_attestation_slot, &proposed);
                            }
                        }
                        ExecClearTuple(w.old_slot);
                    }
                    if (wanted) pfree(wanted);
                }
                index_endscan(iscan);
                index_close(idx, NoLock);
            }
            lp_vec_free(&probe_claims);

            MeasureFillCtx fctx = { NULL, ac, aw, al, ag, atok, ascore, apos, atrust, false };
            for (size_t i = begin; i < end; i++) {
                CHECK_FOR_INTERRUPTS();
                fctx.item = &items.v[i];
                if (items.v[i].found) {
                    if (!items.v[i].unchanged)
                        lp_pg_attr_writer_update_tid(&w, &items.v[i].tid, lp_pg_attr_fill_attestation_slot, &fctx, false);
                } else {
                    TupleTableSlot *ins_slot = lp_pg_attr_writer_acquire_insert_slot(&w);
                    lp_pg_attr_fill_attestation_slot(NULL, ins_slot, &fctx);
                    lp_pg_attr_writer_commit_insert_slot(&w);
                }
            }
            lp_pg_attr_writer_flush_inserts(&w);
            lp_pg_attr_writer_close(&w);
            begin = end;
        }
        lp_idmap_free(fresh_wits);
        CommandCounterIncrement();
    }

    lp_idmap *derived_claims = NULL;
    uint16_t derived_buckets = 0;
    if (derive_affected && bucket_mask != 0 && items.n > 0) {
        derived_claims = lp_idmap_sized(sizeof(uint8));
        for (size_t i = 0; i < items.n; i++) {
            bool fresh;
            uint8 *tier = lp_idmap_get(derived_claims, &items.v[i].claim, &fresh);
            if (fresh) *tier = items.v[i].claim_tier;
            else if (*tier != items.v[i].claim_tier) *tier = 0;
            derived_buckets |= (uint16_t)(1u << (items.v[i].claim.b[0] >> 4));
        }
    }
    lp_vec_free(&items);
    if (new_wmap) lp_idmap_free(new_wmap);

    int64 consensus_rows = 0;
    if (derive_affected) {
        if (derived_claims && lp_idmap_count(derived_claims) > 0)
            consensus_rows = lp_pg_attr_attest_tiered(InvalidOid, native_id, derived_claims, derived_buckets, derived_claims);
        if (derived_claims) lp_idmap_free(derived_claims);
    } else if (OidIsValid(affected_oid) && bucket_mask != 0 && sub_mask != 0) {
        lp_idmap *claims = lp_idmap_new();
        uint16_t buckets = 0;
        lp_pg_attr_collect_stage_claims_masked(affected_oid, native_id, bucket_mask, sub_mask, claims, &buckets);
        if (lp_idmap_count(claims) > 0)
            consensus_rows = lp_pg_attr_attest_stage_core(InvalidOid, native_id, claims, buckets);
        lp_idmap_free(claims);
    }

    TupleDesc desc;
    if (get_call_result_type(fcinfo, NULL, &desc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR, (errmsg("laplace_stage_publish_attestations requires composite result")));
    Datum vals[3] = { Int64GetDatum(admitted), Int64GetDatum(consensus_rows), Int64GetDatum(range.rows) };
    bool nulls[3] = { false, false, false };
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(BlessTupleDesc(desc), vals, nulls)));
}
