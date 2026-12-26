#include "attribution_internal.h"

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

    LOCKMODE delta_lock = OidIsValid(affected_oid) ? AccessExclusiveLock : AccessShareLock;
    lp_pg_attr_require_stage_kind(pending_oid, false, "laplace_accumulate_series requires distinct UNLOGGED stage tables");
    lp_pg_attr_require_stage_kind_lock(delta_oid, false, false, delta_lock, "laplace_accumulate_series requires distinct UNLOGGED stage tables");
    lp_pg_attr_require_rel_priv(pending_oid, ACL_SELECT | ACL_INSERT | ACL_UPDATE);
    lp_pg_attr_require_rel_priv(delta_oid, OidIsValid(affected_oid) ? (ACL_SELECT | ACL_TRUNCATE) : ACL_SELECT);
    if (OidIsValid(affected_oid)) {
        lp_pg_attr_require_stage_kind(affected_oid, true, "laplace_stage_flush_claims requires distinct UNLOGGED stage tables");
        lp_pg_attr_require_rel_priv(affected_oid, ACL_SELECT | ACL_INSERT);
    }

    Oid physicality = lp_pg_relation("physicality");
    Oid native_id = get_atttype(physicality, get_attnum(physicality, "entity"));

    Relation delta = table_open(delta_oid, delta_lock);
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
