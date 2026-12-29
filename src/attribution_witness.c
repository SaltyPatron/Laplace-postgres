/* Series delta application, witness registration, and witness trunk measurement
 * (laplace_apply_series, laplace_register_witnesses, laplace_measure_witness). */
#include "attribution_internal.h"
#include "publication_batch.h"

typedef struct {
    lp_id claim, witness, lineage;
    int64 games, tokens;
    double score, trust;
    int32 pos;
    bool has_lin, has_pos, staged;
} ApplyDeltaRow;

typedef struct {
    ItemPointerData tid;
    size_t delta_idx;
} ApplyUpdateTarget;

typedef struct {
    const ApplyDeltaRow *row;
    AttrNumber a_claim, a_wit, a_lin, a_games, a_tok, a_score, a_pos, a_trust;
    bool preserve_other_cols;
} ApplyWriteCtx;

static void write_apply_slot(TupleTableSlot *old_s, TupleTableSlot *new_s, void *context)
{
    const ApplyWriteCtx *c = context;
    const ApplyDeltaRow *s = c->row;
    if (c->preserve_other_cols) {
        ExecClearTuple(new_s);
        int natts = new_s->tts_tupleDescriptor->natts;
        for (int col = 0; col < natts; col++) {
            new_s->tts_values[col] = old_s->tts_values[col];
            new_s->tts_isnull[col] = old_s->tts_isnull[col];
        }
    } else {
        new_s->tts_values[c->a_claim - 1] = PointerGetDatum(&s->claim); new_s->tts_isnull[c->a_claim - 1] = false;
        new_s->tts_values[c->a_wit - 1] = PointerGetDatum(&s->witness); new_s->tts_isnull[c->a_wit - 1] = false;
        new_s->tts_values[c->a_lin - 1] = s->has_lin ? PointerGetDatum(&s->lineage) : (Datum)0;
        new_s->tts_isnull[c->a_lin - 1] = !s->has_lin;
    }
    new_s->tts_values[c->a_games - 1] = Int64GetDatum(s->games); new_s->tts_isnull[c->a_games - 1] = false;
    new_s->tts_values[c->a_tok - 1] = Int64GetDatum(s->tokens); new_s->tts_isnull[c->a_tok - 1] = false;
    new_s->tts_values[c->a_score - 1] = Float8GetDatum(s->score); new_s->tts_isnull[c->a_score - 1] = false;
    new_s->tts_values[c->a_pos - 1] = s->has_pos ? Int32GetDatum(s->pos) : (Datum)0;
    new_s->tts_isnull[c->a_pos - 1] = !s->has_pos;
    new_s->tts_values[c->a_trust - 1] = Float8GetDatum(s->trust); new_s->tts_isnull[c->a_trust - 1] = false;
    ExecStoreVirtualTuple(new_s);
}

PG_FUNCTION_INFO_V1(laplace_apply_series);
Datum laplace_apply_series(PG_FUNCTION_ARGS)
{
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_apply_series requires distinct UNLOGGED stage tables")));
    Oid pending_oid = PG_GETARG_OID(0);
    Oid delta_oid = PG_GETARG_OID(1);
    if (pending_oid == delta_oid)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_apply_series requires distinct UNLOGGED stage tables")));
    lp_pg_attr_require_stage_kind(pending_oid, false, "laplace_apply_series requires distinct UNLOGGED stage tables");
    lp_pg_attr_require_stage_kind_lock(delta_oid, false, false, AccessExclusiveLock, "laplace_apply_series requires distinct UNLOGGED stage tables");
    lp_pg_attr_require_rel_priv(pending_oid, ACL_SELECT | ACL_INSERT | ACL_UPDATE);
    lp_pg_attr_require_rel_priv(delta_oid, ACL_SELECT | ACL_TRUNCATE);

    Oid physicality = lp_pg_relation("physicality");
    Oid native_id = get_atttype(physicality, get_attnum(physicality, "entity"));

    Relation delta = table_open(delta_oid, AccessExclusiveLock);
    AttrNumber dc = lp_pg_attr_require_attnum(delta_oid, "claim", native_id, NULL);
    AttrNumber dw = lp_pg_attr_require_attnum(delta_oid, "witness", native_id, NULL);
    AttrNumber dl = lp_pg_attr_require_attnum(delta_oid, "lineage", native_id, NULL);
    AttrNumber dg = lp_pg_attr_require_attnum(delta_oid, "games", InvalidOid, NULL);
    AttrNumber dtok = lp_pg_attr_require_attnum(delta_oid, "tokens", InvalidOid, NULL);
    AttrNumber dsc = lp_pg_attr_require_attnum(delta_oid, "score", InvalidOid, NULL);
    AttrNumber dpos = lp_pg_attr_require_attnum(delta_oid, "position", INT4OID, NULL);
    AttrNumber dtr = lp_pg_attr_require_attnum(delta_oid, "trust", InvalidOid, NULL);
    AttrNumber dstaged = lp_pg_attr_require_attnum(delta_oid, "staged", BOOLOID, NULL);
    Oid tdg = get_atttype(delta_oid, dg), tdt = get_atttype(delta_oid, dtok);
    Oid tdsc = get_atttype(delta_oid, dsc), tdtr = get_atttype(delta_oid, dtr);

    lp_vec(ApplyDeltaRow) rows = {0};
    lp_idmap *changed_claims = lp_idmap_new();
    lp_strmap *staged_map = lp_strmap_sized(sizeof(size_t));
    uint16_t buckets = 0;

    Snapshot snap = GetActiveSnapshot();
    TableScanDesc dscan = table_beginscan(delta, snap, 0, NULL);
    TupleTableSlot *dslot = table_slot_create(delta, NULL);
    while (table_scan_getnextslot(dscan, ForwardScanDirection, dslot)) {
        CHECK_FOR_INTERRUPTS();
        bool nul;
        ApplyDeltaRow r = {0};
        Datum v = slot_getattr(dslot, dc, &nul);
        if (nul) ereport(ERROR, (errcode(ERRCODE_NOT_NULL_VIOLATION), errmsg("null value in column \"claim\"")));
        memcpy(r.claim.b, DatumGetPointer(v), 16);
        lp_idmap_put(changed_claims, &r.claim, NULL);
        buckets |= (uint16_t)(1u << (r.claim.b[0] >> 4));
        v = slot_getattr(dslot, dw, &nul);
        if (nul) ereport(ERROR, (errcode(ERRCODE_NOT_NULL_VIOLATION), errmsg("null value in column \"witness\"")));
        memcpy(r.witness.b, DatumGetPointer(v), 16);
        v = slot_getattr(dslot, dl, &nul);
        r.has_lin = !nul;
        if (!nul) memcpy(r.lineage.b, DatumGetPointer(v), 16);
        r.games = lp_pg_attr_read_int64_slot(dslot, dg, tdg, &nul);
        r.tokens = lp_pg_attr_read_int64_slot(dslot, dtok, tdt, &nul);
        r.score = lp_pg_attr_read_float8_slot(dslot, dsc, tdsc, &nul);
        v = slot_getattr(dslot, dpos, &nul);
        r.has_pos = !nul;
        if (!nul) r.pos = DatumGetInt32(v);
        r.trust = lp_pg_attr_read_float8_slot(dslot, dtr, tdtr, &nul);
        v = slot_getattr(dslot, dstaged, &nul);
        r.staged = !nul && DatumGetBool(v);

        size_t idx = rows.n;
        lp_push(&rows, r);
        if (r.staged) {
            uint8_t key[49];
            lp_pg_attr_cwl_key_pack(key, &r.claim, &r.witness, r.has_lin, &r.lineage);
            bool fresh = false;
            size_t *slot_idx = lp_strmap_get(staged_map, key, sizeof key, &fresh);
            if (fresh) *slot_idx = idx;
        }
        ExecClearTuple(dslot);
    }
    ExecDropSingleTupleTableSlot(dslot);
    table_endscan(dscan);
    table_close(delta, NoLock);

    if (rows.n > 0) {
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

        lp_vec(ApplyUpdateTarget) updates = {0};
        if (lp_strmap_count(staged_map) > 0) {
            Oid idxOid = lp_pg_attr_find_cwl_index(w.rel, ac, aw, al, false);
            if (OidIsValid(idxOid)) {
                Relation idx = index_open(idxOid, AccessShareLock);
                IndexScanDesc iscan = index_beginscan(w.rel, idx, w.snap, NULL, 3, 0);
                for (size_t i = 0; i < rows.n; i++) {
                    if (!rows.v[i].staged) continue;
                    const ApplyDeltaRow *r = &rows.v[i];
                    ScanKeyData sk[3];
                    lp_pg_attr_init_cwl_scankeys(sk, idx, native_id, &r->claim, &r->witness, r->has_lin, &r->lineage);
                    index_rescan(iscan, sk, 3, NULL, 0);
                    while (index_getnext_slot(iscan, ForwardScanDirection, w.old_slot)) {
                        lp_push(&updates, ((ApplyUpdateTarget){ w.old_slot->tts_tid, i }));
                        ExecClearTuple(w.old_slot);
                    }
                }
                index_endscan(iscan);
                index_close(idx, NoLock);
            } else {
                TableScanDesc pscan = table_beginscan(w.rel, w.snap, 0, NULL);
                while (table_scan_getnextslot(pscan, ForwardScanDirection, w.old_slot)) {
                    CHECK_FOR_INTERRUPTS();
                    bool mc, mw, ml;
                    Datum vc = slot_getattr(w.old_slot, ac, &mc);
                    Datum vw = slot_getattr(w.old_slot, aw, &mw);
                    Datum vl = slot_getattr(w.old_slot, al, &ml);
                    if (!mc && !mw) {
                        uint8_t key[49];
                        lp_pg_attr_cwl_key_pack(key, (const lp_id *)DatumGetPointer(vc), (const lp_id *)DatumGetPointer(vw),
                                                !ml, ml ? NULL : (const lp_id *)DatumGetPointer(vl));
                        size_t *match = lp_strmap_lookup(staged_map, key, sizeof key);
                        if (match) lp_push(&updates, ((ApplyUpdateTarget){ w.old_slot->tts_tid, *match }));
                    }
                    ExecClearTuple(w.old_slot);
                }
                table_endscan(pscan);
            }
        }

        ApplyWriteCtx ctx = {
            .a_claim = ac, .a_wit = aw, .a_lin = al, .a_games = ag,
            .a_tok = atok, .a_score = ascore, .a_pos = apos, .a_trust = atrust,
            .preserve_other_cols = true
        };
        for (size_t i = 0; i < updates.n; i++) {
            CHECK_FOR_INTERRUPTS();
            ctx.row = &rows.v[updates.v[i].delta_idx];
            lp_pg_attr_writer_update_tid(&w, &updates.v[i].tid, write_apply_slot, &ctx, true);
        }
        lp_vec_free(&updates);

        bool *assigned = palloc0(sizeof(bool) * (size_t)w.td->natts);
        assigned[ac - 1] = assigned[aw - 1] = assigned[al - 1] = assigned[ag - 1] = true;
        assigned[atok - 1] = assigned[ascore - 1] = assigned[apos - 1] = assigned[atrust - 1] = true;
        ctx.preserve_other_cols = false;
        for (size_t i = 0; i < rows.n; i++) {
            if (rows.v[i].staged) continue;
            CHECK_FOR_INTERRUPTS();
            ExecClearTuple(w.new_slot);
            lp_pg_attr_writer_fill_unset(&w, assigned);
            ctx.row = &rows.v[i];
            write_apply_slot(NULL, w.new_slot, &ctx);
            lp_pg_attr_writer_insert_new_slot(&w);
        }
        pfree(assigned);
        lp_pg_attr_writer_close(&w);
        CommandCounterIncrement();
    }
    lp_strmap_free(staged_map);
    lp_vec_free(&rows);

    int64 affected = lp_pg_attr_attest_stage_core(pending_oid, native_id, changed_claims, buckets);
    lp_idmap_free(changed_claims);
    lp_pg_truncate_rel(delta_oid, InvalidOid);
    PG_RETURN_INT64(affected);
}

static int measure_attest_cmp(const void *a, const void *b)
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

void lp_pg_attr_fill_attestation_slot(TupleTableSlot *old_s, TupleTableSlot *new_s, void *context)
{
    (void)old_s;
    const MeasureFillCtx *c = context;
    const MeasureAttestItem *m = c->item;
    ExecClearTuple(new_s);
    memset(new_s->tts_isnull, 0, sizeof(bool) * (size_t)new_s->tts_tupleDescriptor->natts);
    for (int col = 0; col < new_s->tts_tupleDescriptor->natts; col++)
        if (TupleDescAttr(new_s->tts_tupleDescriptor, col)->attisdropped) new_s->tts_isnull[col] = true;
    new_s->tts_values[c->ac - 1] = PointerGetDatum(&m->claim);
    new_s->tts_values[c->aw - 1] = PointerGetDatum(&m->witness);
    if (m->has_lin) {
        new_s->tts_values[c->al - 1] = PointerGetDatum(&m->lineage);
    } else {
        new_s->tts_isnull[c->al - 1] = true;
    }
    new_s->tts_values[c->ag - 1] = Int64GetDatum(m->games);
    new_s->tts_values[c->atok - 1] = Int64GetDatum(m->tokens);
    new_s->tts_values[c->ascore - 1] = Float8GetDatum(m->score);
    if (m->has_pos) {
        new_s->tts_values[c->apos - 1] = Int32GetDatum(m->pos);
    } else {
        new_s->tts_isnull[c->apos - 1] = true;
    }
    if (m->has_trust) {
        new_s->tts_values[c->atrust - 1] = Float8GetDatum(m->trust);
    } else {
        new_s->tts_isnull[c->atrust - 1] = true;
    }
    ExecStoreVirtualTuple(new_s);
}

static int witness_reg_cmp(const void *a, const void *b)
{
    const WitnessRegItem *x = a, *y = b;
    int c = (x->partition > y->partition) - (x->partition < y->partition);
    return c ? c : lp_id_cmp(&x->id, &y->id);
}

static MeasureAttestItem registration_item(const WitnessRegItem *reg)
{
    return (MeasureAttestItem){.claim=reg->id, .witness=reg->id, .lineage=reg->lineage,
        .trust=reg->trust, .has_lin=reg->has_lin, .has_trust=true};
}

int64 lp_pg_attr_upsert_witness_registrations(WitnessRegItem *regs, size_t n, Oid native_id)
{
    if (!n) return 0;
    Oid att_oid = lp_pg_relation("attestation");
    lp_pg_attr_require_rel_priv(att_oid, ACL_SELECT | ACL_INSERT | ACL_UPDATE);
    Relation parent = table_open(att_oid, AccessShareLock);
    PartitionKey pkey = RelationGetPartitionKey(parent);
    PartitionDesc pdesc = pkey ? RelationGetPartitionDesc(parent, true) : NULL;
    for (size_t i = 0; i < n; i++)
        regs[i].partition = lp_pg_enrichment_partition(att_oid, pkey, pdesc, PointerGetDatum(&regs[i].id));
    table_close(parent, NoLock);

    lp_sort(regs, n, sizeof(*regs), witness_reg_cmp);
    size_t keep = 0;
    for (size_t i = 0; i < n; i++) {
        if (keep > 0 && lp_id_eq(&regs[keep - 1].id, &regs[i].id))
            regs[keep - 1] = regs[i];
        else
            regs[keep++] = regs[i];
    }
    n = keep;

    const Oid *parts = NULL, *aux = NULL;
    int nparts = lp_pg_canonical_partitions("attestation", &parts, NULL, &aux, NULL);
    int64 written = 0;

    for (size_t begin = 0; begin < n;) {
        CHECK_FOR_INTERRUPTS();
        size_t end = begin + 1;
        while (end < n && regs[end].partition == regs[begin].partition) end++;

        Oid partOid = regs[begin].partition;
        Oid auxOid = InvalidOid;
        for (int p = 0; p < nparts; p++) if (parts[p] == partOid) { auxOid = aux[p]; break; }
        if (!OidIsValid(auxOid))
            ereport(ERROR, (errmsg("Native witness registration: attestation partition missing attestation_witness_reg index")));

        PgRelWriter w;
        lp_pg_attr_writer_open(&w, partOid, false);
        AttrNumber ac = get_attnum(partOid, "claim");
        AttrNumber aw = get_attnum(partOid, "witness");
        AttrNumber al = get_attnum(partOid, "lineage");
        AttrNumber ag = get_attnum(partOid, "games");
        AttrNumber atok = get_attnum(partOid, "tokens");
        AttrNumber ascore = get_attnum(partOid, "score");
        AttrNumber apos = get_attnum(partOid, "position");
        AttrNumber atrust = get_attnum(partOid, "trust");

        Relation idx = index_open(auxOid, AccessShareLock);
        Oid eq_op = get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
        RegProcedure eq_proc = get_opcode(eq_op);
        IndexScanDesc iscan = index_beginscan(w.rel, idx, w.snap, NULL, 1, 0);
        for (size_t i = begin; i < end; i++) {
            ScanKeyData sk;
            ScanKeyEntryInitialize(&sk, 0, 1, BTEqualStrategyNumber, native_id,
                                   idx->rd_indcollation[0], eq_proc, PointerGetDatum(&regs[i].id));
            index_rescan(iscan, &sk, 1, NULL, 0);
            if (index_getnext_slot(iscan, ForwardScanDirection, w.old_slot)) {
                regs[i].tid = w.old_slot->tts_tid;
                regs[i].found = true;
                MeasureAttestItem item = registration_item(&regs[i]);
                MeasureFillCtx proposed = {&item, ac, aw, al, ag, atok, ascore, apos, atrust, false};
                regs[i].unchanged = lp_pg_attr_row_matches(&w, lp_pg_attr_fill_attestation_slot, &proposed);
                ExecClearTuple(w.old_slot);
            }
        }
        index_endscan(iscan);
        index_close(idx, NoLock);

        for (size_t i = begin; i < end; i++) {
            MeasureAttestItem item = registration_item(&regs[i]);
            MeasureFillCtx fctx = { &item, ac, aw, al, ag, atok, ascore, apos, atrust, false };
            if (regs[i].found) {
                if (regs[i].unchanged ||
                    lp_pg_attr_writer_update_tid(&w, &regs[i].tid, lp_pg_attr_fill_attestation_slot, &fctx, false))
                    written++;
            } else {
                lp_pg_attr_fill_attestation_slot(NULL, w.new_slot, &fctx);
                lp_pg_attr_writer_insert_new_slot(&w);
                written++;
            }
        }
        lp_pg_attr_writer_close(&w);
        begin = end;
    }
    if (written > 0) CommandCounterIncrement();
    return written;
}

static int64 register_rows(Oid wit_oid, bytea *payload)
{
    Oid att_oid = lp_pg_relation("attestation");
    Oid native_id = get_atttype(att_oid, get_attnum(att_oid, "claim"));

    LpBatchReader *batch = payload ? lp_batch_open(payload, 3, (Oid[]){native_id, native_id, FLOAT8OID}) : NULL;
    Relation wrel = batch ? NULL : table_open(wit_oid, AccessShareLock);
    AttrNumber w_id = batch ? 1 : lp_pg_attr_require_attnum(wit_oid, "id", native_id, NULL);
    AttrNumber w_lin = batch ? 2 : lp_pg_attr_require_attnum(wit_oid, "lineage", native_id, NULL);
    AttrNumber w_tr = batch ? 3 : lp_pg_attr_require_attnum(wit_oid, "trust", InvalidOid, NULL);
    Oid tw_tr = batch ? FLOAT8OID : get_atttype(wit_oid, w_tr);

    lp_vec(WitnessRegItem) regs = {0};
    Snapshot snap = GetActiveSnapshot();
    TableScanDesc scan = batch ? NULL : table_beginscan(wrel, snap, 0, NULL);
    TupleTableSlot *slot = batch ? lp_batch_slot(batch) : table_slot_create(wrel, NULL);
    while (batch ? lp_batch_next(batch) : table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
        CHECK_FOR_INTERRUPTS();
        bool ni = false, nl = false, nt = false;
        WitnessRegItem r = {0};
        Datum di = slot_getattr(slot, w_id, &ni);
        if (ni) ereport(ERROR, (errcode(ERRCODE_NOT_NULL_VIOLATION), errmsg("null value in column \"id\"")));
        memcpy(r.id.b, DatumGetPointer(di), sizeof(lp_id));
        Datum dl = slot_getattr(slot, w_lin, &nl);
        r.has_lin = !nl;
        if (!nl) memcpy(r.lineage.b, DatumGetPointer(dl), sizeof(lp_id));
        r.trust = lp_pg_attr_read_float8_slot(slot, w_tr, tw_tr, &nt);
        if (nt || !isfinite(r.trust) || r.trust < -1.0 || r.trust > 1.0)
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("laplace_register_witnesses: invalid witness trust")));
        lp_push(&regs, r);
        ExecClearTuple(slot);
    }
    if (batch) lp_batch_close(batch);
    else {
        ExecDropSingleTupleTableSlot(slot);
        table_endscan(scan);
        table_close(wrel, NoLock);
    }

    int64 written = lp_pg_attr_upsert_witness_registrations(regs.v, regs.n, native_id);
    lp_vec_free(&regs);
    return written;
}

void lp_batch_witnesses(bytea *witnesses)
{
    register_rows(InvalidOid, witnesses);
}

PG_FUNCTION_INFO_V1(laplace_register_witnesses);
Datum laplace_register_witnesses(PG_FUNCTION_ARGS)
{
    if (PG_ARGISNULL(0))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_register_witnesses requires a witness stage table")));
    Oid wit_oid = PG_GETARG_OID(0);
    lp_pg_attr_require_stage_kind(wit_oid, true, "laplace_register_witnesses requires an UNLOGGED or TEMP witness stage table");
    lp_pg_attr_require_rel_priv(wit_oid, ACL_SELECT);

    PG_RETURN_INT64(register_rows(wit_oid, NULL));
}

static void collect_measure_root(const lp_id *id, const lp_id *lineage, double trust, void *context)
{
    (void)lineage;
    (void)trust;
    *(int64 *)lp_idmap_get(context, id, NULL) = 0;
}

/* Retain complete roots on a transaction boundary. Current MVCC-visible
 * row counts size the work, never decide whether a root needs recovery.
 * An unmeasured or oversized witness is indivisible, even on restart. */
PG_FUNCTION_INFO_V1(laplace_measurement_batches);
Datum laplace_measurement_batches(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_measurement_batches", &td);
    lp_idmap *roots = lp_idmap_sized(sizeof(int64));
    PG_TRY(); {
        if (PG_ARGISNULL(0)) {
            lp_pg_scan_all_witnesses(collect_measure_root, roots);
        } else {
            int n;
            lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &n);
            lp_pg_lookup_witnesses(ids, n, true, collect_measure_root, roots);
            pfree(ids);
        }
        lp_pg_count_testimony(roots);
        Oid el = get_element_type(TupleDescAttr(td, 0)->atttypid);
        int64 budget = Min((int64)LP_PG_CONSENSUS_CHUNK_CLAIMS,
                           (int64)work_mem * 1024 / (int64)(sizeof(MeasureAttestItem) + sizeof(PgContainedSeriesRow)));
        for (size_t start = 0; start < lp_idmap_count(roots);) {
            CHECK_FOR_INTERRUPTS();
            int64 rows = 0;
            size_t end = start;
            while (end < lp_idmap_count(roots) && end - start < PG_WRITER_BATCH) {
                int64 count = *(int64 *)lp_idmap_at(roots, end);
                if (end > start && (!count || count > budget - rows)) break;
                end++;
                rows += count;
                if (!count || rows >= budget) break;
            }
            ArrayType *batch = id_array_of(el, lp_idmap_keys(roots) + start, (int)(end - start));
            Datum values[2] = {PointerGetDatum(batch), Int64GetDatum(rows)};
            bool nulls[2] = {false, false};
            set_put(fcinfo, ts, td, values, nulls);
            pfree(batch);
            start = end;
        }
    } PG_FINALLY(); {
        lp_idmap_free(roots);
    } PG_END_TRY();
    PG_RETURN_NULL();
}

static int64 measure_registered(const lp_id *roots, int n)
{
    PgContainedSeriesRows series = {0};
    lp_pg_contained_series(roots, n, &series);
    if (!series.n) { lp_vec_free(&series); return 0; }

    Oid att_oid = lp_pg_relation("attestation");
    lp_pg_attr_require_rel_priv(att_oid, ACL_SELECT | ACL_INSERT | ACL_UPDATE);
    Oid native_id = get_atttype(att_oid, get_attnum(att_oid, "claim"));
    Relation parent = table_open(att_oid, AccessShareLock);
    PartitionKey pkey = RelationGetPartitionKey(parent);
    PartitionDesc pdesc = pkey ? RelationGetPartitionDesc(parent, true) : NULL;

    MeasureAttestItemVec items = {0};
    for (size_t i = 0; i < series.n; i++) {
        const PgContainedSeriesRow *s = &series.v[i];
        if (!isfinite(s->games) || s->games <= 0 || s->games > 9007199254740992.0) continue;
        int64 games = (int64)llround(s->games);
        int64 tokens = Max((int64)llround(s->tokens), games);
        double score = fmin(1.0, fmax(0.0, s->score / s->games));
        MeasureAttestItem item = {
            .claim = s->claim,
            .witness = s->trunk,
            .games = games,
            .tokens = tokens,
            .score = score,
            .pos = s->position,
            .has_pos = (s->position != 0),
            .has_lin = s->has_dependence,
            .lineage = s->has_dependence ? s->dependence_root : (lp_id){0},
            .has_trust = s->has_dependence,
            .trust = s->has_dependence ? s->dependence_trust : 0.0,
            .partition = lp_pg_enrichment_partition(att_oid, pkey, pdesc, PointerGetDatum(&s->claim))
        };
        lp_push(&items, item);
    }
    table_close(parent, NoLock);
    lp_vec_free(&series);
    if (!items.n) { lp_vec_free(&items); return 0; }

    lp_sort(items.v, items.n, sizeof(*items.v), measure_attest_cmp);
    /* Merge any duplicate resolved (claim, witness, lineage) rows by summing games/tokens and weighting score. */
    size_t keep = 0;
    for (size_t i = 0; i < items.n; i++) {
        if (keep > 0 && items.v[keep - 1].partition == items.v[i].partition
            && lp_id_eq(&items.v[keep - 1].claim, &items.v[i].claim)
            && lp_id_eq(&items.v[keep - 1].witness, &items.v[i].witness)
            && items.v[keep - 1].has_lin == items.v[i].has_lin
            && (!items.v[i].has_lin || lp_id_eq(&items.v[keep - 1].lineage, &items.v[i].lineage))) {
            MeasureAttestItem *dst = &items.v[keep - 1];
            const MeasureAttestItem *src = &items.v[i];
            int64 total_games = dst->games + src->games;
            double total_wins = dst->score * (double)dst->games + src->score * (double)src->games;
            dst->games = total_games;
            dst->tokens += src->tokens;
            dst->score = total_games > 0 ? fmin(1.0, fmax(0.0, total_wins / (double)total_games)) : 0.0;
            if (src->has_pos && (!dst->has_pos || src->pos < dst->pos)) { dst->pos = src->pos; dst->has_pos = true; }
            if (src->has_trust) {
                dst->trust = dst->has_trust ? fmax(dst->trust, src->trust) : src->trust;
                dst->has_trust = true;
            }
        } else {
            items.v[keep++] = items.v[i];
        }
    }
    items.n = keep;

    const Oid *parts = NULL, *pks = NULL;
    int nparts = lp_pg_canonical_partitions("attestation", &parts, &pks, NULL, NULL);
    int64 affected = 0;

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
        Relation idx = index_open(pkOid, AccessShareLock);

        AttrNumber ac = get_attnum(partOid, "claim");
        AttrNumber aw = get_attnum(partOid, "witness");
        AttrNumber al = get_attnum(partOid, "lineage");
        AttrNumber ag = get_attnum(partOid, "games");
        AttrNumber atok = get_attnum(partOid, "tokens");
        AttrNumber ascore = get_attnum(partOid, "score");
        AttrNumber apos = get_attnum(partOid, "position");
        AttrNumber atrust = get_attnum(partOid, "trust");

        IndexScanDesc iscan = index_beginscan(w.rel, idx, w.snap, NULL, 3, 0);
        for (size_t i = begin; i < end; i++) {
            if (!((i - begin) & 255)) CHECK_FOR_INTERRUPTS();
            MeasureAttestItem *m = &items.v[i];
            ScanKeyData sk[3];
            lp_pg_attr_init_cwl_scankeys(sk, idx, native_id, &m->claim, &m->witness, m->has_lin, &m->lineage);
            index_rescan(iscan, sk, 3, NULL, 0);
            if (index_getnext_slot(iscan, ForwardScanDirection, w.old_slot)) {
                m->tid = w.old_slot->tts_tid;
                m->found = true;
                MeasureFillCtx proposed = {m, ac, aw, al, ag, atok, ascore, apos, atrust, false};
                m->unchanged = lp_pg_attr_row_matches(&w, lp_pg_attr_fill_attestation_slot, &proposed);
                ExecClearTuple(w.old_slot);
            }
        }
        index_endscan(iscan);
        index_close(idx, NoLock);

        MeasureFillCtx fctx = { NULL, ac, aw, al, ag, atok, ascore, apos, atrust, false };
        for (size_t i = begin; i < end; i++) {
            CHECK_FOR_INTERRUPTS();
            fctx.item = &items.v[i];
            if (items.v[i].found) {
                if (items.v[i].unchanged ||
                    lp_pg_attr_writer_update_tid(&w, &items.v[i].tid, lp_pg_attr_fill_attestation_slot, &fctx, false))
                    affected++;
            } else {
                TupleTableSlot *slot = lp_pg_attr_writer_acquire_insert_slot(&w);
                lp_pg_attr_fill_attestation_slot(NULL, slot, &fctx);
                lp_pg_attr_writer_commit_insert_slot(&w);
                affected++;
            }
        }
        lp_pg_attr_writer_close(&w);
        begin = end;
    }

    lp_vec_free(&items);
    if (affected > 0) CommandCounterIncrement();
    return affected;
}

/* Revalidate registrations in the batch's own snapshot. The procedure may
 * have committed an earlier batch since its initial witness selection. */
static int64 measure_witnesses(const lp_id *ids, int n)
{
    lp_idmap *roots = lp_idmap_sized(sizeof(int64));
    int64 affected = 0;
    PG_TRY(); {
        lp_pg_lookup_witnesses(ids, n, true, collect_measure_root, roots);
        if (lp_idmap_count(roots))
            affected = measure_registered(lp_idmap_keys(roots), (int)lp_idmap_count(roots));
    } PG_FINALLY(); {
        lp_idmap_free(roots);
    } PG_END_TRY();
    return affected;
}

PG_FUNCTION_INFO_V1(laplace_measure_witness);
Datum laplace_measure_witness(PG_FUNCTION_ARGS)
{
    PG_RETURN_INT64(measure_witnesses((const lp_id *)PG_GETARG_POINTER(0), 1));
}

PG_FUNCTION_INFO_V1(laplace_measure_witness_batch);
Datum laplace_measure_witness_batch(PG_FUNCTION_ARGS)
{
    int n;
    lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &n);
    int64 affected = measure_witnesses(ids, n);
    pfree(ids);
    PG_RETURN_INT64(affected);
}
