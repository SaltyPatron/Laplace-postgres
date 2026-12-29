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
    size_t len = geo_length(path);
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
        for (int h = 0; h < 256; h++)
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
    lp_pg_scan_claims_by_mask((lp_mask256){.w={claim_bit}}, replay_verify_collect_claim, &mctx);
    MemoryContextDelete(row_ctx);

    PgEvaluatedSeries eval = {0};
    if (lp_idmap_count(valid_claims) > 0)
        lp_pg_attr_eval_series_ex(InvalidOid, native_id, valid_claims, NULL,
                                  PG_RIVALRY_GROUP_ONLY, true, CurrentMemoryContext, &eval);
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

