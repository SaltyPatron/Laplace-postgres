/* Trunk presence, keyset-paginated library trunks, boolean presence bitmaps,
 * known-file presence, and attestation/standing tally SQL operators. */
#include "frontier_index_internal.h"

typedef lp_vec(lp_id) FiIdVec;
typedef struct { FiIdVec *ids; } WitnessListCtx;

static void collect_witness_id(const lp_id *id, const lp_id *lineage, double trust, void *context)
{
    (void)lineage; (void)trust;
    WitnessListCtx *ctx = context;
    lp_push(ctx->ids, *id);
}

static void collect_trunk_start(const lp_id *id, Datum path, Datum mask, void *context)
{
    (void)id; (void)mask;
    Geo g = geo_of(path);
    if (g.p.n > 0) {
        lp_id first = lp_path_id(g.p, 0);
        lp_idmap_put((lp_idmap *)context, &first, NULL);
    }
}

PG_FUNCTION_INFO_V1(laplace_present_trunks);
Datum laplace_present_trunks(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_present_trunks", &td);
    if (PG_ARGISNULL(0)) return (Datum)0;
    int count = 0; lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &count);
    if (count <= 0) { pfree(ids); return (Datum)0; }
    FiIdVec witnesses = {0};
    lp_idmap *started = lp_idmap_new();
    PG_TRY(); {
        WitnessListCtx wctx = {&witnesses};
        lp_pg_scan_all_witnesses(collect_witness_id, &wctx);
        if (witnesses.n > 0)
            lp_pg_lookup_paths(witnesses.v, witnesses.n, false, collect_trunk_start, started);
        for (int i = 0; i < count; i++) {
            if (lp_idmap_find(started, &ids[i]) < 0) continue;
            Datum v[2] = {Int64GetDatum((int64)i + 1), id_datum(&ids[i])};
            bool nl[2] = {false, false};
            set_put(fcinfo, ts, td, v, nl);
            pfree(DatumGetPointer(v[1]));
        }
    } PG_FINALLY(); {
        lp_vec_free(&witnesses);
        lp_idmap_free(started);
        pfree(ids);
    } PG_END_TRY();
    return (Datum)0;
}

typedef struct {
    Relation part, idx;
    TupleTableSlot *slot;
    IndexScanDesc scan;
    AttrNumber a_ent, a_tier, a_path, a_mask;
    lp_id cur_id;
    Datum cur_tier, cur_path, cur_mask;
    bool active;
} LibPagePartScan;

static bool lib_page_next(LibPagePartScan *sc, lp_mask file_mask, MemoryContext row_ctx)
{
    while (index_getnext_slot(sc->scan, ForwardScanDirection, sc->slot)) {
        CHECK_FOR_INTERRUPTS();
        bool ne = true, nt = true, np = true, nm = true;
        Datum de = slot_getattr(sc->slot, sc->a_ent, &ne);
        Datum dt = slot_getattr(sc->slot, sc->a_tier, &nt);
        Datum dp = slot_getattr(sc->slot, sc->a_path, &np);
        Datum dm = slot_getattr(sc->slot, sc->a_mask, &nm);
        if (!ne && !nt && !np && !nm && (lp_pg_phys_mask_w0(dm) & file_mask) != 0) {
            MemoryContext old = MemoryContextSwitchTo(row_ctx);
            memcpy(sc->cur_id.b, DatumGetPointer(de), sizeof(lp_id));
            sc->cur_tier = dt;
            sc->cur_path = PointerGetDatum(PG_DETOAST_DATUM_COPY(dp));
            sc->cur_mask = dm;
            MemoryContextSwitchTo(old);
            ExecClearTuple(sc->slot);
            sc->active = true;
            return true;
        }
        ExecClearTuple(sc->slot);
    }
    sc->active = false;
    return false;
}

/* Keyset-paginated library trunks across canonical physicality partitions in entity ID order. */
PG_FUNCTION_INFO_V1(laplace_library_page);
Datum laplace_library_page(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_library_page", &td);
    bool has_after = !PG_ARGISNULL(0);
    lp_id after = {0};
    if (has_after) {
        const lp_id *p = (const lp_id *)PG_GETARG_POINTER(0);
        after = *p;
    }
    int page_limit = PG_ARGISNULL(1) ? 64 : PG_GETARG_INT32(1);
    if (page_limit < 1) page_limit = 1;
    if (page_limit > 1000) page_limit = 1000;

    lp_mask file_mask = lp_pg_kind_mask("file");
    Oid target = lp_pg_relation("physicality");
    const char *selected[] = {"entity", "tier", "path", "mask"};
    const char *column;
    Relation parent = lp_pg_read_parent(target, &column, selected, 4);
    AttrNumber a_ent = get_attnum(target, "entity");
    Oid native_id = get_atttype(target, a_ent);
    PartitionKey pkey = RelationGetPartitionKey(parent);
    bool by_id = (pkey && pkey->partnatts == 1 && pkey->partattrs[0] == a_ent);
    table_close(parent, NoLock);

    const Oid *parts = NULL, *pks = NULL;
    int nparts = lp_pg_canonical_partitions("physicality", &parts, &pks, NULL, NULL);
    Snapshot snap = GetActiveSnapshot();
    MemoryContext caller = CurrentMemoryContext;
    MemoryContext row_ctx = AllocSetContextCreate(caller, "laplace_library_page row", ALLOCSET_DEFAULT_SIZES);
    int emitted = 0;

    if (!by_id) {
        LibPagePartScan *scans = palloc0((Size)Max(nparts, 1) * sizeof(*scans));
        PG_TRY(); {
            for (int p = 0; p < nparts; p++) {
                LibPagePartScan *sc = &scans[p];
                sc->part = table_open(parts[p], AccessShareLock);
                sc->a_ent = get_attnum(parts[p], "entity");
                sc->a_tier = get_attnum(parts[p], "tier");
                sc->a_path = get_attnum(parts[p], "path");
                sc->a_mask = get_attnum(parts[p], "mask");
                Oid pk_oid = pks[p];
                if (!OidIsValid(pk_oid)) pk_oid = lp_pg_fi_find_unique_col_btree(sc->part, sc->a_ent);
                if (!OidIsValid(pk_oid)) ereport(ERROR, (errmsg("laplace_library_page: missing entity B-tree on partition %d", p)));
                sc->idx = index_open(pk_oid, AccessShareLock);
                sc->slot = table_slot_create(sc->part, NULL);
                ScanKeyData sk;
                int nkeys = 0;
                if (has_after) {
                    Oid gt_op = get_opfamily_member(sc->idx->rd_opfamily[0], native_id, native_id, BTGreaterStrategyNumber);
                    ScanKeyEntryInitialize(&sk, 0, 1, BTGreaterStrategyNumber, native_id,
                                           sc->idx->rd_indcollation[0], get_opcode(gt_op), PointerGetDatum(&after));
                    nkeys = 1;
                }
                sc->scan = index_beginscan(sc->part, sc->idx, snap, NULL, nkeys, 0);
                index_rescan(sc->scan, nkeys ? &sk : NULL, nkeys, NULL, 0);
                (void)lib_page_next(sc, file_mask, row_ctx);
            }
            while (emitted < page_limit) {
                CHECK_FOR_INTERRUPTS();
                int best = -1;
                for (int p = 0; p < nparts; p++) {
                    if (!scans[p].active) continue;
                    if (best < 0 || memcmp(scans[p].cur_id.b, scans[best].cur_id.b, sizeof(lp_id)) < 0)
                        best = p;
                }
                if (best < 0) break;
                LibPagePartScan *sc = &scans[best];
                Datum d_ent = id_datum(&sc->cur_id);
                Datum v[4] = { d_ent, sc->cur_tier, sc->cur_path, sc->cur_mask };
                bool nl[4] = { false, false, false, false };
                set_put(fcinfo, ts, td, v, nl);
                pfree(DatumGetPointer(d_ent));
                pfree(DatumGetPointer(sc->cur_path));
                emitted++;
                if (emitted < page_limit)
                    (void)lib_page_next(sc, file_mask, row_ctx);
            }
        } PG_FINALLY(); {
            for (int p = 0; p < nparts; p++) {
                if (scans[p].scan) index_endscan(scans[p].scan);
                if (scans[p].slot) ExecDropSingleTupleTableSlot(scans[p].slot);
                if (scans[p].idx) index_close(scans[p].idx, NoLock);
                if (scans[p].part) table_close(scans[p].part, NoLock);
            }
            pfree(scans);
            MemoryContextSwitchTo(caller);
            MemoryContextDelete(row_ctx);
        } PG_END_TRY();
        return (Datum)0;
    }

    int start_p = (has_after && nparts == 256) ? (int)after.b[0] : 0;

    PG_TRY();
    {
        for (int p = start_p; p < nparts && emitted < page_limit; p++) {
            CHECK_FOR_INTERRUPTS();
            Relation part = table_open(parts[p], AccessShareLock);
            Oid pk_oid = pks[p];
            if (!OidIsValid(pk_oid)) pk_oid = RelationGetPrimaryKeyIndex(part, false);
            if (!OidIsValid(pk_oid)) {
                table_close(part, NoLock);
                ereport(ERROR, (errmsg("laplace_library_page: missing primary key on physicality partition %d", p)));
            }
            Relation idx = index_open(pk_oid, AccessShareLock);
            TupleTableSlot *slot = table_slot_create(part, NULL);

            bool use_key = has_after && (nparts != 256 || p == start_p);
            ScanKeyData sk;
            int nkeys = 0;
            if (use_key) {
                Oid gt_op = get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, BTGreaterStrategyNumber);
                RegProcedure gt_proc = get_opcode(gt_op);
                ScanKeyEntryInitialize(&sk, 0, 1, BTGreaterStrategyNumber, native_id,
                                       idx->rd_indcollation[0], gt_proc, PointerGetDatum(&after));
                nkeys = 1;
            }
            IndexScanDesc scan = index_beginscan(part, idx, snap, NULL, nkeys, 0);
            index_rescan(scan, nkeys ? &sk : NULL, nkeys, NULL, 0);
            while (emitted < page_limit && index_getnext_slot(scan, ForwardScanDirection, slot)) {
                CHECK_FOR_INTERRUPTS();
                bool ne = true, nt = true, np = true, nm = true;
                Datum de = slot_getattr(slot, a_ent, &ne);
                Datum dt = slot_getattr(slot, get_attnum(parts[p], "tier"), &nt);
                Datum dp = slot_getattr(slot, get_attnum(parts[p], "path"), &np);
                Datum dm = slot_getattr(slot, get_attnum(parts[p], "mask"), &nm);
                if (!ne && !nt && !np && !nm && (lp_pg_phys_mask_w0(dm) & file_mask) != 0) {
                    MemoryContextSwitchTo(row_ctx);
                    Datum v[4] = { de, dt, dp, dm };
                    bool nl[4] = { false, false, false, false };
                    set_put(fcinfo, ts, td, v, nl);
                    MemoryContextSwitchTo(caller);
                    MemoryContextReset(row_ctx);
                    emitted++;
                }
                ExecClearTuple(slot);
            }
            index_endscan(scan);
            ExecDropSingleTupleTableSlot(slot);
            index_close(idx, NoLock);
            table_close(part, NoLock);
        }
    }
    PG_FINALLY();
    {
        MemoryContextSwitchTo(caller);
        MemoryContextDelete(row_ctx);
    }
    PG_END_TRY();
    return (Datum)0;
}

static void present_mask_row(TupleTableSlot *slot, const PresenceKey *key, void *context)
{
    (void)slot;
    ((Datum *)context)[key->ordinal - 1] = BoolGetDatum(true);
}

/* Direct-AM boolean presence bitmap aligned with the caller's entity ID array. */
PG_FUNCTION_INFO_V1(laplace_present_mask);
Datum laplace_present_mask(PG_FUNCTION_ARGS)
{
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();
    int count = 0;
    lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &count);
    const char *column;
    Relation parent = lp_pg_presence_parent(lp_pg_relation("entity"), &column, 1);
    if (count <= 0) {
        table_close(parent, NoLock);
        pfree(ids);
        PG_RETURN_ARRAYTYPE_P(construct_empty_array(BOOLOID));
    }
    if ((Size)count > MaxAllocHugeSize / sizeof(PresenceKey))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("laplace_present_mask: array exceeds addressable memory")));
    Datum *present = palloc(sizeof(Datum) * (Size)count);
    for (int i = 0; i < count; i++) present[i] = BoolGetDatum(false);
    PresenceKey *keys = palloc_extended((Size)count * sizeof(*keys), MCXT_ALLOC_HUGE);
    for (int i = 0; i < count; i++) keys[i] = (PresenceKey){ .id = ids[i], .ordinal = (int64)i + 1 };
    lp_pg_indexed_keys(parent, column, keys, (size_t)count, present_mask_row, present);
    table_close(parent, NoLock);
    ArrayType *out = construct_array(present, count, BOOLOID, sizeof(bool), true, TYPALIGN_CHAR);
    pfree(keys);
    pfree(present);
    pfree(ids);
    PG_RETURN_ARRAYTYPE_P(out);
}

static void known_files_mark_bit(TupleTableSlot *slot, const PresenceKey *key, void *context)
{
    (void)slot;
    typedef struct { lp_idmap *state; const lp_id *uniq; uint8 bit; } MarkCtx;
    MarkCtx *ctx = context;
    uint8 *flags = lp_idmap_lookup(ctx->state, &ctx->uniq[key->ordinal - 1]);
    if (flags) *flags |= ctx->bit;
}

/* Direct-AM file trunk presence: IDs present in both canonical entity and physicality. */
PG_FUNCTION_INFO_V1(laplace_known_files);
Datum laplace_known_files(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_known_files", &td);
    if (PG_ARGISNULL(0)) return (Datum)0;
    int count = 0;
    lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &count);
    const char *ent_col = NULL, *phys_col = NULL;
    Relation ent_parent = lp_pg_presence_parent(lp_pg_relation("entity"), &ent_col, 1);
    Relation phys_parent = lp_pg_presence_parent(lp_pg_relation("physicality"), &phys_col, 1);
    if (count <= 0) {
        table_close(phys_parent, NoLock);
        table_close(ent_parent, NoLock);
        pfree(ids);
        return (Datum)0;
    }

    lp_idmap *state = lp_idmap_sized(sizeof(uint8));
    PG_TRY();
    {
        for (int i = 0; i < count; i++) {
            bool fresh = false;
            uint8 *f = lp_idmap_get(state, &ids[i], &fresh);
            if (fresh) *f = 0;
        }
        size_t nuniq = lp_idmap_count(state);
        const lp_id *uniq = lp_idmap_keys(state);
        PresenceKey *keys = palloc_extended(nuniq * sizeof(*keys), MCXT_ALLOC_HUGE);
        for (size_t i = 0; i < nuniq; i++) keys[i] = (PresenceKey){ .id = uniq[i], .ordinal = (int64)i + 1 };

        struct { lp_idmap *state; const lp_id *uniq; uint8 bit; } mctx = { state, uniq, 1 };
        lp_pg_indexed_keys(ent_parent, ent_col, keys, nuniq, known_files_mark_bit, &mctx);

        size_t nphys = 0;
        for (size_t i = 0; i < nuniq; i++) {
            uint8 *f = lp_idmap_at(state, i);
            if ((*f & 1) != 0) keys[nphys++] = (PresenceKey){ .id = uniq[i], .ordinal = (int64)i + 1 };
        }
        if (nphys > 0) {
            mctx.bit = 2;
            lp_pg_indexed_keys(phys_parent, phys_col, keys, nphys, known_files_mark_bit, &mctx);
        }
        pfree(keys);

        for (int i = 0; i < count; i++) {
            uint8 *f = lp_idmap_lookup(state, &ids[i]);
            if (f && *f == 3) {
                Datum v[2] = { Int64GetDatum((int64)i + 1), id_datum(&ids[i]) };
                bool nl[2] = { false, false };
                set_put(fcinfo, ts, td, v, nl);
                pfree(DatumGetPointer(v[1]));
            }
        }
    }
    PG_FINALLY();
    {
        table_close(phys_parent, NoLock);
        table_close(ent_parent, NoLock);
        lp_idmap_free(state);
        pfree(ids);
    }
    PG_END_TRY();
    return (Datum)0;
}

/* Direct-AM total attestation games per claim ID, keyed by request ordinal. */
PG_FUNCTION_INFO_V1(laplace_attestation_games);
Datum laplace_attestation_games(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_attestation_games", &td);
    if (PG_ARGISNULL(0)) return (Datum)0;
    int count = 0;
    lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &count);
    if (count <= 0) {
        pfree(ids);
        return (Datum)0;
    }

    PgAttrRows rows = {0};
    lp_idmap *sums = lp_idmap_sized(sizeof(int64));
    PG_TRY();
    {
        lp_pg_read_attestation_pk(ids, count, NULL, &rows, NULL);
        for (size_t i = 0; i < rows.n; i++) {
            const PgAttrRow *r = &rows.v[i];
            int64 add = (int64)r->games;
            bool fresh = false;
            int64 *acc = lp_idmap_get(sums, &r->claim, &fresh);
            if (fresh) *acc = 0;
            if (add > 0 && *acc > PG_INT64_MAX - add)
                ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE), errmsg("laplace_attestation_games: sum exceeds bigint")));
            *acc += add;
        }
        for (int i = 0; i < count; i++) {
            int64 *acc = lp_idmap_lookup(sums, &ids[i]);
            if (acc) {
                Datum v[2] = { Int64GetDatum((int64)i + 1), Int64GetDatum(*acc) };
                bool nl[2] = { false, false };
                set_put(fcinfo, ts, td, v, nl);
            }
        }
    }
    PG_FINALLY();
    {
        lp_vec_free(&rows);
        lp_idmap_free(sums);
        pfree(ids);
    }
    PG_END_TRY();
    return (Datum)0;
}

static void standing_count_visit(TupleTableSlot *slot, const PresenceKey *key, void *context)
{
    (void)slot;
    (void)key;
    (*(int64 *)context)++;
}

/* Direct-AM count of distinct requested claim IDs with and without consensus rows. */
PG_FUNCTION_INFO_V1(laplace_standing_counts);
Datum laplace_standing_counts(PG_FUNCTION_ARGS)
{
    TupleDesc desc;
    if (get_call_result_type(fcinfo, NULL, &desc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR, (errmsg("laplace_standing_counts requires composite result")));
    const char *selected[] = { "claim" }, *column = NULL;
    Relation parent = lp_pg_read_parent(lp_pg_relation("consensus"), &column, selected, 1);

    int count = 0;
    lp_id *ids = PG_ARGISNULL(0) ? NULL : ids_of(PG_GETARG_ARRAYTYPE_P(0), &count);
    int64 nuniq = 0, matched = 0;
    if (count > 0) {
        lp_sort(ids, (size_t)count, sizeof(lp_id), lp_pg_fi_cmp_lp_id);
        size_t u = 1;
        for (int i = 1; i < count; i++)
            if (!lp_id_eq(&ids[u - 1], &ids[i])) ids[u++] = ids[i];
        nuniq = (int64)u;
        PresenceKey *keys = palloc_extended(u * sizeof(*keys), MCXT_ALLOC_HUGE);
        for (size_t i = 0; i < u; i++) keys[i] = (PresenceKey){ .id = ids[i], .ordinal = (int64)i + 1 };
        lp_pg_indexed_keys(parent, column, keys, u, standing_count_visit, &matched);
        pfree(keys);
    }
    if (ids) pfree(ids);
    table_close(parent, NoLock);

    Datum vals[2] = { Int64GetDatum(matched), Int64GetDatum(nuniq - matched) };
    bool nulls[2] = { false, false };
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(BlessTupleDesc(desc), vals, nulls)));
}

/* Direct-AM attestation count: total testimony rows when NULL, or distinct claims for one witness. */
PG_FUNCTION_INFO_V1(laplace_attestation_count);
Datum laplace_attestation_count(PG_FUNCTION_ARGS)
{
    Oid target = lp_pg_relation("attestation");
    const char *selected[] = { "claim", "witness" }, *column = NULL;
    Relation parent = lp_pg_read_parent(target, &column, selected, 2);
    table_close(parent, NoLock);

    const Oid *parts = NULL;
    int nparts = lp_pg_canonical_partitions("attestation", &parts, NULL, NULL, NULL);
    Snapshot snap = GetActiveSnapshot();
    bool by_witness = (PG_NARGS() > 0 && !PG_ARGISNULL(0));
    int64 total = 0;

    if (!by_witness) {
        for (int p = 0; p < nparts; p++) {
            CHECK_FOR_INTERRUPTS();
            Relation part = table_open(parts[p], AccessShareLock);
            AttrNumber ac = get_attnum(parts[p], "claim");
            AttrNumber aw = get_attnum(parts[p], "witness");
            TableScanDesc scan = table_beginscan(part, snap, 0, NULL);
            TupleTableSlot *slot = table_slot_create(part, NULL);
            while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
                CHECK_FOR_INTERRUPTS();
                bool nc = true, nw = true;
                Datum dc = slot_getattr(slot, ac, &nc);
                Datum dw = slot_getattr(slot, aw, &nw);
                if (!nc && !nw && !lp_id_eq((const lp_id *)DatumGetPointer(dc), (const lp_id *)DatumGetPointer(dw)))
                    total++;
                ExecClearTuple(slot);
            }
            ExecDropSingleTupleTableSlot(slot);
            table_endscan(scan);
            table_close(part, NoLock);
        }
        PG_RETURN_INT64(total);
    }

    lp_id witness;
    memcpy(witness.b, PG_GETARG_POINTER(0), sizeof(lp_id));
    Oid native_id = get_atttype(target, get_attnum(target, "witness"));
    lp_idmap *claims = lp_idmap_new();
    PG_TRY();
    {
        for (int p = 0; p < nparts; p++) {
            CHECK_FOR_INTERRUPTS();
            Relation part = table_open(parts[p], AccessShareLock);
            AttrNumber ac = get_attnum(parts[p], "claim");
            AttrNumber aw = get_attnum(parts[p], "witness");
            Oid widx_oid = InvalidOid;
            List *idxs = RelationGetIndexList(part);
            ListCell *lc;
            foreach(lc, idxs) {
                Oid ioid = lfirst_oid(lc);
                Relation cand = index_open(ioid, AccessShareLock);
                if (cand->rd_rel->relam == BTREE_AM_OID && cand->rd_index &&
                    cand->rd_index->indisvalid && cand->rd_index->indisready && cand->rd_index->indislive &&
                    cand->rd_indpred == NIL && cand->rd_index->indnkeyatts >= 1 &&
                    cand->rd_index->indkey.values[0] == aw) {
                    widx_oid = ioid;
                    index_close(cand, NoLock);
                    break;
                }
                index_close(cand, NoLock);
            }
            list_free(idxs);

            TupleTableSlot *slot = table_slot_create(part, NULL);
            if (OidIsValid(widx_oid)) {
                Relation idx = index_open(widx_oid, AccessShareLock);
                Oid eq_op = get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
                ScanKeyData sk;
                ScanKeyEntryInitialize(&sk, 0, 1, BTEqualStrategyNumber, native_id,
                                       idx->rd_indcollation[0], get_opcode(eq_op), PointerGetDatum(witness.b));
                bool index_only = (idx->rd_index->indnkeyatts >= 2 &&
                                   idx->rd_index->indkey.values[1] == ac &&
                                   index_can_return(idx, 2));
                IndexScanDesc scan = index_beginscan(part, idx, snap, NULL, 1, 0);
                if (index_only) scan->xs_want_itup = true;
                index_rescan(scan, &sk, 1, NULL, 0);
                if (index_only) {
                    Buffer vmbuf = InvalidBuffer;
                    ItemPointer tid;
                    while ((tid = index_getnext_tid(scan, ForwardScanDirection)) != NULL) {
                        CHECK_FOR_INTERRUPTS();
                        if (!VM_ALL_VISIBLE(part, ItemPointerGetBlockNumber(tid), &vmbuf)) {
                            if (!index_fetch_heap(scan, slot)) continue;
                            ExecClearTuple(slot);
                        }
                        bool nc = true;
                        Datum dc = index_getattr(scan->xs_itup, 2, scan->xs_itupdesc, &nc);
                        if (!nc && !lp_id_eq((const lp_id *)DatumGetPointer(dc), &witness))
                            lp_idmap_put(claims, (const lp_id *)DatumGetPointer(dc), NULL);
                    }
                    if (vmbuf != InvalidBuffer) ReleaseBuffer(vmbuf);
                } else {
                    while (index_getnext_slot(scan, ForwardScanDirection, slot)) {
                        CHECK_FOR_INTERRUPTS();
                        bool nc = true;
                        Datum dc = slot_getattr(slot, ac, &nc);
                        if (!nc && !lp_id_eq((const lp_id *)DatumGetPointer(dc), &witness))
                            lp_idmap_put(claims, (const lp_id *)DatumGetPointer(dc), NULL);
                        ExecClearTuple(slot);
                    }
                }
                index_endscan(scan);
                index_close(idx, NoLock);
            } else {
                TableScanDesc scan = table_beginscan(part, snap, 0, NULL);
                while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
                    CHECK_FOR_INTERRUPTS();
                    bool nc = true, nw = true;
                    Datum dw = slot_getattr(slot, aw, &nw);
                    if (!nw && lp_id_eq((const lp_id *)DatumGetPointer(dw), &witness)) {
                        Datum dc = slot_getattr(slot, ac, &nc);
                        if (!nc && !lp_id_eq((const lp_id *)DatumGetPointer(dc), &witness))
                            lp_idmap_put(claims, (const lp_id *)DatumGetPointer(dc), NULL);
                    }
                    ExecClearTuple(slot);
                }
                table_endscan(scan);
            }
            ExecDropSingleTupleTableSlot(slot);
            table_close(part, NoLock);
        }
        total = (int64)lp_idmap_count(claims);
    }
    PG_FINALLY();
    {
        lp_idmap_free(claims);
    }
    PG_END_TRY();
    PG_RETURN_INT64(total);
}
