/* Stage presence, carrier compatibility, partition-directed metadata enrichment,
 * and GIN pending-list maintenance. */
#include "enrichment_internal.h"

void lp_pg_truncate_rel(Oid rel1, Oid rel2)
{
    TruncateStmt *stmt = makeNode(TruncateStmt);
    stmt->relations = list_make1(makeRangeVar(get_namespace_name(get_rel_namespace(rel1)), get_rel_name(rel1), -1));
    if (OidIsValid(rel2))
        stmt->relations = lappend(stmt->relations, makeRangeVar(get_namespace_name(get_rel_namespace(rel2)), get_rel_name(rel2), -1));
    stmt->restart_seqs = false;
    stmt->behavior = DROP_RESTRICT;
    ExecuteTruncate(stmt);
}

static long enrichment_fetch_rows(void)
{
    Size tuple = MAXALIGN(sizeof(HeapTupleData)) + MAXALIGN(SizeofHeapTupleHeader)
        + sizeof(HeapTuple) + MAXALIGN(sizeof(Oid) + sizeof(lp_id) + sizeof(ItemPointerData));
    Size live = Max(tuple + sizeof(EnrichmentKey),
                    sizeof(EnrichmentKey) + sizeof(Datum) + 3 * (sizeof(lp_id) + sizeof(ItemPointerData)));
    uint64 budget = (uint64)work_mem * 1024;
    Size count = Max((uint64)1, budget / live);
    count = Min(count, MaxAllocSize / sizeof(EnrichmentKey));
    count = Min(count, MaxAllocSize / sizeof(Datum));
    count = Min(count, (MaxAllocSize - ARR_OVERHEAD_NONULLS(1)) / sizeof(lp_id));
    return (long)Min(count, (Size)INT_MAX);
}

int lp_pg_enr_oid_cmp(const void *a, const void *b)
{
    Oid x = *(const Oid *)a, y = *(const Oid *)b;
    return (x > y) - (x < y);
}

bool lp_pg_enr_stage_is_private_unlogged(Relation rel, bool allow_temp)
{
    if (rel->rd_rel->relkind != RELKIND_RELATION) return false;
    Oid ns = RelationGetNamespace(rel);
    Oid stage_ns = get_namespace_oid("stage", true);
    if (OidIsValid(stage_ns) && ns == stage_ns && rel->rd_rel->relpersistence == RELPERSISTENCE_UNLOGGED)
        return true;
    if (allow_temp && isTempNamespace(ns) && rel->rd_rel->relpersistence == RELPERSISTENCE_TEMP)
        return true;
    return false;
}

/* ---------------------------------------------------------------- stage presence & compatibility */
typedef struct {
    FunctionCallInfo call;
    Tuplestorestate *rows;
    TupleDesc descriptor;
    Relation parent;
    const char *column;
    PresenceKey *keys;
    int used, capacity;
    int64 ordinal;
} PresenceBatch;

static void presence_flush(PresenceBatch *batch)
{
    if (!batch->used) return;
    lp_pg_presence_keys(batch->call, batch->rows, batch->descriptor, batch->parent, batch->column, batch->keys, batch->used);
    batch->used = 0;
}

PG_FUNCTION_INFO_V1(laplace_present_stage);
Datum laplace_present_stage(PG_FUNCTION_ARGS)
{
    TupleDesc descriptor;
    Tuplestorestate *output = set_begin(fcinfo, "laplace_present_stage", &descriptor);
    Oid input = PG_GETARG_OID(0), target = PG_GETARG_OID(1);
    const char *id_column = NameStr(*PG_GETARG_NAME(2));
    const char *present_column = NameStr(*PG_GETARG_NAME(3));
    Relation stage = table_open(input, ShareLock);
    AttrNumber a_id = InvalidAttrNumber, a_pres = InvalidAttrNumber;
    if (lp_pg_enr_stage_is_private_unlogged(stage, true)) {
        a_id = get_attnum(input, id_column);
        a_pres = get_attnum(input, present_column);
    }
    if (!lp_pg_enr_stage_is_private_unlogged(stage, true) || a_pres == InvalidAttrNumber ||
        get_atttype(input, a_pres) != BOOLOID || a_id == InvalidAttrNumber)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_present_stage requires a private stage ID set and boolean presence column")));
    const char *column;
    Relation parent = lp_pg_presence_parent(target, &column, 1);
    if (get_atttype(input, a_id) != get_atttype(target, get_attnum(target, column)))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_present_stage requires Native content IDs")));

    int capacity = (int)enrichment_fetch_rows();
    PresenceBatch batch = {fcinfo, output, descriptor, parent, column, palloc(sizeof(PresenceKey) * (Size)capacity), 0, capacity, 0};
    TableScanDesc scan = table_beginscan(stage, GetActiveSnapshot(), 0, NULL);
    TupleTableSlot *slot = table_slot_create(stage, NULL);
    while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
        CHECK_FOR_INTERRUPTS();
        bool null_p = false, null_id = false;
        Datum pres = slot_getattr(slot, a_pres, &null_p);
        if (!null_p && DatumGetBool(pres)) { ExecClearTuple(slot); continue; }
        Datum id = slot_getattr(slot, a_id, &null_id);
        if (null_id)
            ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED), errmsg("laplace_present_stage: null Native ID")));
        batch.keys[batch.used++] = (PresenceKey){.id = *(const lp_id *)DatumGetPointer(id), .ordinal = ++batch.ordinal};
        if (batch.used == batch.capacity) presence_flush(&batch);
        ExecClearTuple(slot);
    }
    presence_flush(&batch);
    ExecDropSingleTupleTableSlot(slot);
    table_endscan(scan);
    pfree(batch.keys);
    table_close(parent, NoLock);
    table_close(stage, NoLock);
    PG_RETURN_NULL();
}

static bool geom_fast_equal(Datum a, Datum b)
{
    bytea *ga=DatumGetByteaPP(a), *gb=DatumGetByteaPP(b);
    bool equal=VARSIZE_ANY_EXHDR(ga)==VARSIZE_ANY_EXHDR(gb) &&
        !memcmp(VARDATA_ANY(ga),VARDATA_ANY(gb),VARSIZE_ANY_EXHDR(ga));
    if ((Pointer)ga!=DatumGetPointer(a)) pfree(ga);
    if ((Pointer)gb!=DatumGetPointer(b)) pfree(gb);
    return equal;
}

/* Only return an owned replacement geometry for a real annotation change.
 * Stage validation and the writer both use the same complete EWKB merge. */
static Datum check_carrier_compatible(bool is_paths, const lp_id *did, const lp_id *sid,
                                     Datum d_carrier, Datum s_carrier, bool s_carrier_null,
                                     int64 d_hilbert, bool d_hilbert_null,
                                     int64 s_hilbert, bool s_hilbert_null, bool write_path)
{
    if (!lp_id_eq(did, sid)) return (Datum)0;
    if (!s_hilbert_null && (d_hilbert_null || d_hilbert != s_hilbert))
        ereport(ERROR, (errcode(ERRCODE_CHECK_VIOLATION), errmsg("laplace_merge_stage: conflicting identity Hilbert key")));
    if (s_carrier_null || geom_fast_equal(d_carrier, s_carrier)) return (Datum)0;
    /* PostGIS can store the same geometry with or without a cached box. */
    bytea *a = lp_pg_path_export(d_carrier), *b = lp_pg_path_export(s_carrier);
    bool equal = (VARSIZE_ANY_EXHDR(a) == VARSIZE_ANY_EXHDR(b) &&
                  !memcmp(VARDATA_ANY(a), VARDATA_ANY(b), VARSIZE_ANY_EXHDR(a)));
    Datum replacement=(Datum)0;
    if (!equal) {
        bytea *merged=is_paths ? lp_pg_merge_path_ewkb(a,b) : NULL;
        if (!merged)
            ereport(ERROR, (errcode(ERRCODE_CHECK_VIOLATION), errmsg("laplace_merge_stage: conflicting identity data or incompatible path annotations")));
        if (write_path && (VARSIZE_ANY_EXHDR(a)!=VARSIZE_ANY_EXHDR(merged) ||
            memcmp(VARDATA_ANY(a),VARDATA_ANY(merged),VARSIZE_ANY_EXHDR(a))))
            replacement=lp_pg_geom_from_ewkb((const uint8 *)VARDATA_ANY(merged),VARSIZE_ANY_EXHDR(merged),0);
        pfree(merged);
    }
    pfree(a);
    pfree(b);
    return replacement;
}

PG_FUNCTION_INFO_V1(laplace_stage_compatible);
Datum laplace_stage_compatible(PG_FUNCTION_ARGS)
{
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1)) PG_RETURN_BOOL(false);
    if (!lp_id_eq((const lp_id *)PG_GETARG_POINTER(0), (const lp_id *)PG_GETARG_POINTER(1))) PG_RETURN_BOOL(true);
    if (!PG_ARGISNULL(5) && (PG_ARGISNULL(4) || PG_GETARG_INT64(4) != PG_GETARG_INT64(5)))
        ereport(ERROR, (errcode(ERRCODE_CHECK_VIOLATION), errmsg("laplace_merge_stage: conflicting identity Hilbert key")));
    if (PG_ARGISNULL(3)) PG_RETURN_BOOL(true);
    if (PG_ARGISNULL(2) || PG_ARGISNULL(6))
        ereport(ERROR, (errcode(ERRCODE_CHECK_VIOLATION), errmsg("laplace_merge_stage: invalid carrier comparison")));
    check_carrier_compatible(PG_GETARG_BOOL(6),(const lp_id *)PG_GETARG_POINTER(0),
        (const lp_id *)PG_GETARG_POINTER(1),PG_GETARG_DATUM(2),PG_GETARG_DATUM(3),false,
        0,true,0,true,false);
    PG_RETURN_BOOL(true);
}

/* ---------------------------------------------------------------- ACL helpers */
void lp_pg_enr_require_table_or_col_acl(Oid relid, AclMode mode, const char *const *cols, int ncols)
{
    Oid uid = GetUserId();
    if (pg_class_aclcheck(relid, uid, mode) == ACLCHECK_OK) return;
    char *relname = get_rel_name(relid);
    for (int i = 0; i < ncols; i++) {
        AttrNumber att = get_attnum(relid, cols[i]);
        if (att == InvalidAttrNumber || pg_attribute_aclcheck(relid, att, uid, mode) != ACLCHECK_OK)
            aclcheck_error_col(ACLCHECK_NO_PRIV, OBJECT_TABLE, relname ? relname : "relation", cols[i]);
    }
    if (relname) pfree(relname);
}

static void require_enrichment_acls(Oid target, bool paths, bool check_compat)
{
    if (check_enable_rls(target, InvalidOid, false) == RLS_ENABLED)
        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED), errmsg("laplace_enrich_stage does not support RLS on canonical tables")));
    bool has_tier = (get_attnum(target, "tier") != InvalidAttrNumber);
    if (paths) {
        const char *base_sel[4] = {"entity", "tier", "mask", "path"};
        lp_pg_enr_require_table_or_col_acl(target, ACL_SELECT, base_sel, check_compat ? 4 : 3);
        const char *upd_cols[2] = {"tier", "mask"};
        lp_pg_enr_require_table_or_col_acl(target, ACL_UPDATE, upd_cols, 2);
    } else if (has_tier) {
        const char *base_sel[5] = {"id", "tier", "mask", "coord", "hilbert"};
        lp_pg_enr_require_table_or_col_acl(target, ACL_SELECT, base_sel, check_compat ? 5 : 3);
        const char *upd_cols[2] = {"tier", "mask"};
        lp_pg_enr_require_table_or_col_acl(target, ACL_UPDATE, upd_cols, 2);
    } else {
        const char *base_sel[4] = {"id", "mask", "coord", "hilbert"};
        lp_pg_enr_require_table_or_col_acl(target, ACL_SELECT, base_sel, check_compat ? 4 : 2);
        const char *upd_cols[1] = {"mask"};
        lp_pg_enr_require_table_or_col_acl(target, ACL_UPDATE, upd_cols, 1);
    }
}

/* ---------------------------------------------------------------- enrichment kernel */
int lp_pg_enr_stage_enrich_cmp(const void *a, const void *b)
{
    const StageEnrichRow *x = a, *y = b;
    int c = (x->partition > y->partition) - (x->partition < y->partition);
    return c ? c : memcmp(x->id.b, y->id.b, sizeof(lp_id));
}

Oid lp_pg_enr_find_partition_pk(int nparts, const Oid *parts, const Oid *pks, Relation part, Oid partOid)
{
    for (int p = 0; p < nparts; p++)
        if (parts[p] == partOid) return pks[p];
    Oid pk = RelationGetPrimaryKeyIndex(part, false);
    if (!OidIsValid(pk)) ereport(ERROR, (errmsg("Native enrichment: partition %u has no primary index", partOid)));
    return pk;
}

bool lp_pg_enr_canonical_is_by_tier(Oid target, PartitionKey pkey)
{
    AttrNumber a_tier = get_attnum(target, "tier");
    return pkey && pkey->strategy == PARTITION_STRATEGY_RANGE &&
           pkey->partnatts == 1 && a_tier != InvalidAttrNumber &&
           pkey->partattrs[0] == a_tier;
}

Oid lp_pg_enr_route_canonical_partition(Oid target, PartitionKey pkey, PartitionDesc pdesc,
                                        const lp_id *id, int16 tier)
{
    if (lp_pg_enr_canonical_is_by_tier(target, pkey))
        return lp_pg_enrichment_partition(target, pkey, pdesc, Int16GetDatum(tier));
    return lp_pg_enrichment_partition(target, pkey, pdesc, PointerGetDatum(id));
}

uint64 lp_pg_enr_enrich_partition_rows(Oid partOid, Oid pkOid, Oid idtype, bool paths, bool check_compat,
                                       bool update_path_acl_checked, Oid parent_target,
                                       const StageEnrichRow *rows, size_t n, Snapshot snap, bool *touched,
                                       size_t *matched_unique)
{
    const lp_highway *hw = lp_pg_highway();
    Relation part = table_open(partOid, RowExclusiveLock);
    Relation idx = index_open(pkOid, AccessShareLock);
    AttrNumber a_id = get_attnum(partOid, paths ? "entity" : "id");
    AttrNumber a_tier = get_attnum(partOid, "tier");
    AttrNumber a_mask = get_attnum(partOid, "mask");
    AttrNumber a_hilbert = paths ? InvalidAttrNumber : get_attnum(partOid, "hilbert");
    AttrNumber a_carrier = get_attnum(partOid, paths ? "path" : "coord");

    Oid eq_op = get_opfamily_member(idx->rd_opfamily[0], idtype, idtype, BTEqualStrategyNumber);
    RegProcedure eq_proc = get_opcode(eq_op);
    IndexScanDesc scan = index_beginscan(part, idx, snap, NULL, 1, 0);

    TupleDesc part_td = RelationGetDescr(part);
    TupleTableSlot *old_slot = table_slot_create(part, NULL);
    TupleTableSlot *new_slot = table_slot_create(part, NULL);
    EState *estate = NULL;
    ResultRelInfo *rri = NULL;
    uint64 updated = 0;
    size_t matched = 0;
    CommandId cid = GetCurrentCommandId(true);
    bool path_acl_ok = update_path_acl_checked || !paths;
    bool checked_tier_partition = false, is_by_tier = false;

    const size_t chunk_cap = 65536u;
    Datum *vals = palloc(Min(n, chunk_cap) * sizeof(Datum));
    for (size_t c_begin = 0; c_begin < n;) {
        CHECK_FOR_INTERRUPTS();
        int nvals = 0;
        size_t c_end = c_begin;
        while (c_end < n && (size_t)nvals < chunk_cap) {
            if (c_end == c_begin || !lp_id_eq(&rows[c_end].id, &rows[c_end - 1].id))
                vals[nvals++] = PointerGetDatum(&rows[c_end].id);
            size_t next = c_end + 1;
            while (next < n && lp_id_eq(&rows[next].id, &rows[c_end].id)) next++;
            c_end = next;
        }
        ArrayType *wanted = construct_array(vals, nvals, idtype, sizeof(lp_id), false, TYPALIGN_CHAR);
        ScanKeyData sk;
        ScanKeyEntryInitialize(&sk, SK_SEARCHARRAY, 1, BTEqualStrategyNumber, idtype,
            idx->rd_indcollation[0], eq_proc, PointerGetDatum(wanted));
        index_rescan(scan, &sk, 1, NULL, 0);

        size_t at = c_begin;
        while (index_getnext_slot(scan, ForwardScanDirection, old_slot)) {
            CHECK_FOR_INTERRUPTS();
            bool missing = false;
            Datum d_id = slot_getattr(old_slot, a_id, &missing);
            if (missing) ereport(ERROR, (errmsg("Native enrichment: null destination ID")));
            /* A concurrent update can replace old_slot during retry_lock. */
            const lp_id identity = *(const lp_id *)DatumGetPointer(d_id);
            const lp_id *did = &identity;
            while (at < c_end && memcmp(rows[at].id.b, did->b, sizeof(lp_id)) < 0) at++;
            if (at >= c_end || !lp_id_eq(&rows[at].id, did)) { ExecClearTuple(old_slot); continue; }
            matched++;
            /* Collapse duplicate stage rows matching the same ID sequentially against updated tuple state. */
            ItemPointerData tid = old_slot->tts_tid;
            for (; at < c_end && lp_id_eq(&rows[at].id, did); at++) {
                const StageEnrichRow *s = &rows[at];
                retry_lock:
                slot_getallattrs(old_slot);
                bool d_null_t = true, d_null_m = false, d_null_c = false, d_null_h = true;
                Datum d_tier_d = (a_tier != InvalidAttrNumber) ? slot_getattr(old_slot, a_tier, &d_null_t) : (Datum)0;
                Datum d_mask_d = slot_getattr(old_slot, a_mask, &d_null_m);
                Datum d_carrier_d = slot_getattr(old_slot, a_carrier, &d_null_c);
                Datum d_hilb_d = (a_hilbert != InvalidAttrNumber) ? slot_getattr(old_slot, a_hilbert, &d_null_h) : (Datum)0;
                int16 d_tier = (a_tier != InvalidAttrNumber && !d_null_t) ? DatumGetInt16(d_tier_d) : s->tier;
                lp_mask256 d_mask;
                if (paths) d_mask = lp_pg_phys_mask256(d_mask_d);
                else lp_mask256_from64(lp_pg_entity_mask(d_mask_d), &d_mask);
                int64 d_hilbert = d_null_h ? 0 : DatumGetInt64(d_hilb_d);

                Datum new_path = (Datum)0;
                if (check_compat || paths)
                    new_path = check_carrier_compatible(paths, did, &s->id, d_carrier_d, s->carrier, s->carrier_null,
                                                       d_hilbert, d_null_h, s->hilbert, paths || s->hilbert_null, paths);
                bool path_changed = new_path != (Datum)0;

                int16 new_tier = (a_tier != InvalidAttrNumber) ? Min(d_tier, s->tier) : d_tier;
                if (new_tier != d_tier) {
                    Relation parent = table_open(parent_target, AccessShareLock);
                    PartitionKey pkey = RelationGetPartitionKey(parent);
                    if (!checked_tier_partition) {
                        is_by_tier = lp_pg_enr_canonical_is_by_tier(parent_target, pkey);
                        checked_tier_partition = true;
                    }
                    if (is_by_tier) {
                        PartitionDesc pdesc = RelationGetPartitionDesc(parent, true);
                        Oid dest_part = lp_pg_enrichment_partition(parent_target, pkey, pdesc, Int16GetDatum(new_tier));
                        if (dest_part != partOid) {
                            table_close(parent, NoLock);
                            ereport(ERROR, (errcode(ERRCODE_CHECK_VIOLATION),
                                            errmsg("laplace_merge_stage: conflicting entity tier")));
                        }
                    }
                    table_close(parent, NoLock);
                }
                lp_mask256 merged_mask; lp_mask256_zero(&merged_mask);
                if (paths) {
                    if (!lp_mask256_merge(hw, &d_mask, &s->mask, &merged_mask)) {
                        char hex[33]; lp_id_hex(&s->id, hex);
                        ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION),
                                        errmsg("laplace: conflicting enum values or reserved bits in carrier mask merge"),
                                        errdetail("physicality entity=%s tier=%d existing=[%016llx,%016llx,%016llx,%016llx] incoming=[%016llx,%016llx,%016llx,%016llx]",
                                                  hex, (int)d_tier,
                                                  (unsigned long long)d_mask.w[0], (unsigned long long)d_mask.w[1],
                                                  (unsigned long long)d_mask.w[2], (unsigned long long)d_mask.w[3],
                                                  (unsigned long long)s->mask.w[0], (unsigned long long)s->mask.w[1],
                                                  (unsigned long long)s->mask.w[2], (unsigned long long)s->mask.w[3])));
                    }
                } else {
                    lp_mask merged64 = 0;
                    const uint32_t entity_carriers = LP_CARRIER_ROW | LP_CARRIER_ENTITY | LP_CARRIER_OCCURRENCE;
                    if (!lp_mask_merge_carrier(hw, entity_carriers, d_mask.w[0], s->mask.w[0], &merged64)) {
                        char hex[33]; lp_id_hex(&s->id, hex);
                        ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION),
                                        errmsg("laplace: conflicting enum values or reserved bits in carrier mask merge"),
                                        errdetail("entity=%s existing=%016llx incoming=%016llx",
                                                  hex, (unsigned long long)d_mask.w[0], (unsigned long long)s->mask.w[0])));
                    }
                    lp_mask256_from64(merged64, &merged_mask);
                }

                bool mask_same = (memcmp(merged_mask.w, d_mask.w, sizeof(d_mask.w)) == 0);
                if (new_tier == d_tier && mask_same && !path_changed) continue;
                if (path_changed && !path_acl_ok) {
                    const char *pcols[1] = {"path"};
                    lp_pg_enr_require_table_or_col_acl(parent_target, ACL_UPDATE, pcols, 1);
                    path_acl_ok = true;
                }
                if (!estate) {
                    estate = CreateExecutorState();
                    rri = makeNode(ResultRelInfo);
                    InitResultRelInfo(rri, part, 0, NULL, 0);
                    ExecOpenIndices(rri, false);
                }

                ExecClearTuple(new_slot);
                for (int c = 0; c < part_td->natts; c++) {
                    new_slot->tts_values[c] = old_slot->tts_values[c];
                    new_slot->tts_isnull[c] = old_slot->tts_isnull[c];
                }
                if (a_tier != InvalidAttrNumber) {
                    new_slot->tts_values[a_tier - 1] = Int16GetDatum(new_tier);
                    new_slot->tts_isnull[a_tier - 1] = false;
                }
                new_slot->tts_values[a_mask - 1] = paths
                    ? lp_pg_phys_mask256_datum(&merged_mask)
                    : lp_pg_entity_mask_sql(merged_mask.w[0]);
                new_slot->tts_isnull[a_mask - 1] = false;
                if (path_changed) {
                    new_slot->tts_values[a_carrier - 1] = new_path;
                    new_slot->tts_isnull[a_carrier - 1] = false;
                }
                ExecStoreVirtualTuple(new_slot);

                TM_FailureData tmfd;
                LockTupleMode lockmode;
                TU_UpdateIndexes update_indexes = TU_None;
                TM_Result res = table_tuple_update(part, &tid, new_slot, cid, snap, InvalidSnapshot,
                                                   true, &tmfd, &lockmode, &update_indexes);
                if (res == TM_Updated) {
                    ExecClearTuple(new_slot);
                    if (path_changed) pfree(DatumGetPointer(new_path));
                    if (IsolationUsesXactSnapshot())
                        ereport(ERROR, (errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
                                        errmsg("could not serialize access due to concurrent update")));
                    ExecClearTuple(old_slot);
                    if (table_tuple_lock(part, &tid, snap, old_slot, cid, lockmode, LockWaitBlock,
                                         TUPLE_LOCK_FLAG_FIND_LAST_VERSION, &tmfd) == TM_Ok)
                        goto retry_lock;
                    break;
                }
                if (res == TM_Ok) {
                    updated++;
                    if (touched) *touched = true;
                    if (update_indexes != TU_None) {
                        List *recheck = ExecInsertIndexTuples(rri, new_slot, estate, true, false, NULL, NIL,
                                                              update_indexes == TU_Summarizing);
                        list_free(recheck);
                    }
                }
                ExecClearTuple(new_slot);
                if (path_changed) pfree(DatumGetPointer(new_path));
            }
            ExecClearTuple(old_slot);
        }
        pfree(wanted);
        c_begin = c_end;
    }
    pfree(vals);

    if (rri) ExecCloseIndices(rri);
    if (estate) FreeExecutorState(estate);
    ExecDropSingleTupleTableSlot(new_slot);
    ExecDropSingleTupleTableSlot(old_slot);
    index_endscan(scan);
    index_close(idx, NoLock);
    table_close(part, NoLock);
    if (matched_unique) *matched_unique = matched;
    if (updated) lp_pg_read_changed();
    return updated;
}

static uint64 flush_enrich_batch(Oid parent_target, Relation parent, int nparts, const Oid *parts, const Oid *pks,
                                 Oid idtype, bool paths, bool check_compat, StageEnrichRow *rows, size_t n, Snapshot snap)
{
    if (!n) return 0;
    PartitionKey pkey = RelationGetPartitionKey(parent);
    PartitionDesc pdesc = pkey ? RelationGetPartitionDesc(parent, true) : NULL;
    for (size_t i = 0; i < n; i++)
        rows[i].partition = lp_pg_enr_route_canonical_partition(parent_target, pkey, pdesc, &rows[i].id, rows[i].tier);
    lp_sort(rows, n, sizeof(*rows), lp_pg_enr_stage_enrich_cmp);

    uint64 updated = 0;
    for (size_t begin = 0; begin < n;) {
        size_t end = begin + 1;
        while (end < n && rows[end].partition == rows[begin].partition) end++;
        Relation part = table_open(rows[begin].partition, RowExclusiveLock);
        Oid pkOid = lp_pg_enr_find_partition_pk(nparts, parts, pks, part, rows[begin].partition);
        table_close(part, NoLock);
        updated += lp_pg_enr_enrich_partition_rows(rows[begin].partition, pkOid, idtype, paths, check_compat,
                                                   false, parent_target, rows + begin, end - begin, snap, NULL, NULL);
        begin = end;
    }
    return updated;
}

PG_FUNCTION_INFO_V1(laplace_enrich_stage);
Datum laplace_enrich_stage(PG_FUNCTION_ARGS)
{
    Oid input = PG_GETARG_OID(0), target = PG_GETARG_OID(1);
    Oid schema = lp_pg_schema();
    bool paths = target == get_relname_relid("physicality", schema);
    if (!paths && target != get_relname_relid("entity", schema))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_enrich_stage: target must be the installed entity or physicality relation")));
    Relation stage = table_open(input, AccessShareLock);
    Oid stage_ns = get_namespace_oid("stage", false);
    if (RelationGetNamespace(stage) != stage_ns || stage->rd_rel->relpersistence != RELPERSISTENCE_UNLOGGED ||
        stage->rd_rel->relkind != RELKIND_RELATION)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_enrich_stage requires an UNLOGGED stage input table")));
    List *inputs = find_all_inheritors(input, ShareLock, NULL);
    list_free(inputs);

    const char *key = paths ? "entity" : "id";
    Oid idtype = get_atttype(target, get_attnum(target, key));
    Oid idarray = get_array_type(idtype);
    int16 key_bytes; bool key_byval; char key_align;
    get_typlenbyvalalign(idtype, &key_bytes, &key_byval, &key_align);
    AttrNumber a_id = get_attnum(input, key);
    if (a_id == InvalidAttrNumber || get_atttype(input, a_id) != idtype ||
        key_bytes != sizeof(lp_id) || key_byval || !OidIsValid(idarray))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_enrich_stage requires matching fixed-width Native IDs")));

    bool has_proof = PG_NARGS() > 2;
    bool direct_proof = false;
    lp_idmap *proof_ids = NULL;
    AttrNumber a_pres = InvalidAttrNumber;
    if (has_proof) {
        Oid selected = PG_GETARG_OID(2);
        Relation proof = table_open(selected, ShareLock);
        bool ok = lp_pg_enr_stage_is_private_unlogged(proof, true);
        direct_proof = (selected == input);
        const char *flag = direct_proof ? "present" : paths ? "path_present" : "entity_present";
        AttrNumber pk_att = get_attnum(selected, direct_proof ? key : "id");
        AttrNumber fl_att = get_attnum(selected, flag);
        if (!ok || pk_att == InvalidAttrNumber || fl_att == InvalidAttrNumber ||
            get_atttype(selected, pk_att) != idtype || get_atttype(selected, fl_att) != BOOLOID ||
            PG_GETARG_INT64(3) < 0)
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("laplace_enrich_stage requires a private classified ID set")));
        if (direct_proof) {
            a_pres = fl_att;
        } else {
            proof_ids = lp_idmap_new();
            TableScanDesc ps = table_beginscan(proof, GetActiveSnapshot(), 0, NULL);
            TupleTableSlot *pslot = table_slot_create(proof, NULL);
            while (table_scan_getnextslot(ps, ForwardScanDirection, pslot)) {
                bool nf = false, ni = false;
                Datum fd = slot_getattr(pslot, fl_att, &nf);
                if (!nf && DatumGetBool(fd)) {
                    Datum idd = slot_getattr(pslot, pk_att, &ni);
                    if (!ni) lp_idmap_put(proof_ids, (const lp_id *)DatumGetPointer(idd), NULL);
                }
                ExecClearTuple(pslot);
            }
            ExecDropSingleTupleTableSlot(pslot);
            table_endscan(ps);
        }
        table_close(proof, NoLock);
    }

    require_enrichment_acls(target, paths, has_proof);

    Relation parent = table_open(target, AccessShareLock);
    const Oid *parts = NULL, *pks = NULL;
    int nparts = lp_pg_canonical_partitions(paths ? "physicality" : "entity", &parts, &pks, NULL, NULL);

    bool target_has_tier = (get_attnum(target, "tier") != InvalidAttrNumber);
    AttrNumber a_tier = get_attnum(input, "tier");
    AttrNumber a_mask = get_attnum(input, "mask");
    AttrNumber a_hilbert = paths ? InvalidAttrNumber : get_attnum(input, "hilbert");
    AttrNumber a_carrier = get_attnum(input, paths ? "path" : "coord");
    if (((paths || target_has_tier) && a_tier == InvalidAttrNumber) || a_mask == InvalidAttrNumber)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("laplace_enrich_stage: stage table missing tier/mask")));

    MemoryContext batch_ctx = AllocSetContextCreate(CurrentMemoryContext, "Native enrich batch", ALLOCSET_DEFAULT_SIZES);
    size_t capacity = (size_t)enrichment_fetch_rows();
    StageEnrichRow *rows = palloc(sizeof(StageEnrichRow) * capacity);
    size_t used = 0;
    uint64 updated = 0;

    Snapshot snap = GetActiveSnapshot();
    TableScanDesc scan = table_beginscan(stage, snap, 0, NULL);
    TupleTableSlot *slot = table_slot_create(stage, NULL);
    while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
        CHECK_FOR_INTERRUPTS();
        bool ni = false, nt = false, nm = false;
        Datum id_d = slot_getattr(slot, a_id, &ni);
        if (ni) ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED), errmsg("laplace_enrich_stage: null Native ID")));
        if (has_proof) {
            if (direct_proof) {
                bool np = false; Datum pd = slot_getattr(slot, a_pres, &np);
                if (np || !DatumGetBool(pd)) { ExecClearTuple(slot); continue; }
            } else if (lp_idmap_find(proof_ids, (const lp_id *)DatumGetPointer(id_d)) < 0) {
                ExecClearTuple(slot); continue;
            }
        }
        StageEnrichRow r = {0};
        memcpy(r.id.b, DatumGetPointer(id_d), sizeof(lp_id));
        Datum mask_d = slot_getattr(slot, a_mask, &nm);
        if (a_tier != InvalidAttrNumber) {
            Datum tier_d = slot_getattr(slot, a_tier, &nt);
            if (nt) ereport(ERROR, (errcode(ERRCODE_CHECK_VIOLATION), errmsg("laplace_enrich_stage: null tier or mask")));
            r.tier = DatumGetInt16(tier_d);
        } else {
            r.tier = 0;
        }
        if (nm) ereport(ERROR, (errcode(ERRCODE_CHECK_VIOLATION), errmsg("laplace_enrich_stage: null tier or mask")));
        if (paths) r.mask = lp_pg_phys_mask256(mask_d);
        else lp_mask256_from64(lp_pg_entity_mask(mask_d), &r.mask);
        r.hilbert_null = true;
        r.carrier_null = true;
        if ((has_proof || paths) && a_hilbert != InvalidAttrNumber) {
            Datum hd = slot_getattr(slot, a_hilbert, &r.hilbert_null);
            if (!r.hilbert_null) r.hilbert = DatumGetInt64(hd);
        }
        if ((has_proof || paths) && a_carrier != InvalidAttrNumber) {
            Datum cd = slot_getattr(slot, a_carrier, &r.carrier_null);
            if (!r.carrier_null) {
                r.carrier = geo_copy_to(batch_ctx, cd);
            }
        }
        rows[used++] = r;
        if (used == capacity) {
            updated += flush_enrich_batch(target, parent, nparts, parts, pks, idtype, paths, has_proof, rows, used, snap);
            used = 0;
            MemoryContextReset(batch_ctx);
        }
        ExecClearTuple(slot);
    }
    if (used > 0)
        updated += flush_enrich_batch(target, parent, nparts, parts, pks, idtype, paths, has_proof, rows, used, snap);

    ExecDropSingleTupleTableSlot(slot);
    table_endscan(scan);
    MemoryContextDelete(batch_ctx);
    pfree(rows);
    if (proof_ids) lp_idmap_free(proof_ids);
    table_close(parent, NoLock);
    table_close(stage, NoLock);
    PG_RETURN_INT64((int64)updated);
}

/* ---------------------------------------------------------------- GIN pending-list maintenance */
static Oid resolve_physicality_parent(void)
{
    return lp_pg_relation("physicality");
}

static int64 clean_gin_index_oid(Oid idxOid, Oid tableOid, Oid parentOid, Oid priv_role)
{
    if (pg_class_aclcheck(tableOid, priv_role, ACL_INSERT) != ACLCHECK_OK &&
        pg_class_aclcheck(parentOid, priv_role, ACL_INSERT) != ACLCHECK_OK)
        ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE), errmsg("Laplace ingestion write privileges are required")));
    if (pg_class_aclcheck(tableOid, priv_role, ACL_UPDATE) != ACLCHECK_OK &&
        pg_class_aclcheck(parentOid, priv_role, ACL_UPDATE) != ACLCHECK_OK)
        ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE), errmsg("Laplace ingestion write privileges are required")));

    Relation idx = index_open(idxOid, AccessShareLock);
    Oid owner = idx->rd_rel->relowner;
    index_close(idx, NoLock);

    Oid save_uid; int save_sec;
    GetUserIdAndSecContext(&save_uid, &save_sec);
    int64 cleaned = 0;
    PG_TRY(); {
        SetUserIdAndSecContext(owner, save_sec | SECURITY_LOCAL_USERID_CHANGE);
        cleaned = DatumGetInt64(DirectFunctionCall1(gin_clean_pending_list, ObjectIdGetDatum(idxOid)));
    } PG_FINALLY(); {
        SetUserIdAndSecContext(save_uid, save_sec);
    } PG_END_TRY();
    return cleaned;
}

PG_FUNCTION_INFO_V1(laplace_clean_pending_list);
Datum laplace_clean_pending_list(PG_FUNCTION_ARGS)
{
    Oid index_id = PG_GETARG_OID(0);
    Relation idx = try_relation_open(index_id, AccessShareLock);
    if (!idx)
        ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                        errmsg("index is not an extension-owned Laplace physicality GIN index")));
    bool is_gin = (idx->rd_rel->relkind == RELKIND_INDEX && idx->rd_rel->relam == GIN_AM_OID);
    index_close(idx, NoLock);
    Oid table_id = is_gin ? IndexGetRelation(index_id, true) : InvalidOid;
    const Oid *parts = NULL;
    int nparts = lp_pg_canonical_partitions("physicality", &parts, NULL, NULL, NULL);
    bool is_part = false;
    for (int p = 0; p < nparts; p++)
        if (parts[p] == table_id) { is_part = true; break; }
    Oid ext_oid = get_extension_oid("laplace", true);
    if (!is_gin || !is_part || !OidIsValid(ext_oid) ||
        getExtensionOfObject(RelationRelationId, table_id) != ext_oid)
        ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                        errmsg("index is not an extension-owned Laplace physicality GIN index")));

    Oid role = GetCurrentRoleId();
    Oid caller = OidIsValid(role) ? role : GetSessionUserId();
    PG_RETURN_INT64(clean_gin_index_oid(index_id, table_id, resolve_physicality_parent(), caller));
}

static ArrayType *stage_partition_ids(Oid input)
{
    Relation stage = table_open(input, AccessShareLock);
    Oid target = resolve_physicality_parent();
    Relation parent = table_open(target, AccessShareLock);
    Oid idtype = get_atttype(target, get_attnum(target, "entity"));
    AttrNumber a_ent = get_attnum(input, "entity");
    if (RelationGetNamespace(stage) != get_namespace_oid("stage", false)
        || stage->rd_rel->relpersistence != RELPERSISTENCE_UNLOGGED
        || stage->rd_rel->relkind != RELKIND_RELATION
        || a_ent == InvalidAttrNumber || get_atttype(input, a_ent) != idtype)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_clean_stage requires an UNLOGGED stage table with Native entity IDs")));
    List *inputs = find_all_inheritors(input, ShareLock, NULL);
    list_free(inputs);
    PartitionKey key = RelationGetPartitionKey(parent);
    AttrNumber a_ent_target = get_attnum(target, "entity");
    AttrNumber a_tier_target = get_attnum(target, "tier");
    bool by_tier = (key && key->strategy == PARTITION_STRATEGY_RANGE && key->partnatts == 1 &&
                    a_tier_target != InvalidAttrNumber && key->partattrs[0] == a_tier_target);
    bool by_ent = (key && key->strategy == PARTITION_STRATEGY_RANGE && key->partnatts == 1 &&
                   a_ent_target != InvalidAttrNumber && key->partattrs[0] == a_ent_target);
    if (!by_tier && !by_ent)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_clean_stage requires Native physicality range partitions")));
    AttrNumber a_tier_stage = by_tier ? get_attnum(input, "tier") : InvalidAttrNumber;
    bool stage_has_tier = (a_tier_stage != InvalidAttrNumber && get_atttype(input, a_tier_stage) == INT2OID);
    PartitionDesc pd = RelationGetPartitionDesc(parent, true);
    HASHCTL control = {.keysize = sizeof(Oid), .entrysize = sizeof(Oid)};
    HTAB *touched = hash_create("Native copied path partitions", Max(pd->nparts, 1), &control, HASH_ELEM | HASH_BLOBS);

    size_t id_cap = 0, id_count = 0;
    lp_id *lookup_ids = NULL;
    TableScanDesc scan = table_beginscan(stage, GetActiveSnapshot(), 0, NULL);
    TupleTableSlot *slot = table_slot_create(stage, NULL);
    while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
        CHECK_FOR_INTERRUPTS();
        bool missing = false;
        Datum id = slot_getattr(slot, a_ent, &missing);
        if (missing) ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED), errmsg("laplace_clean_stage: null Native ID")));
        if (by_tier) {
            if (stage_has_tier) {
                bool tmissing = false;
                Datum t = slot_getattr(slot, a_tier_stage, &tmissing);
                if (tmissing) ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED), errmsg("laplace_clean_stage: null tier")));
                Oid partition = lp_pg_enrichment_partition(target, key, pd, t);
                hash_search(touched, &partition, HASH_ENTER, NULL);
            } else {
                if (id_count == id_cap) {
                    id_cap = id_cap ? id_cap * 2 : 256;
                    lookup_ids = lookup_ids ? repalloc(lookup_ids, id_cap * sizeof(lp_id))
                                            : palloc(id_cap * sizeof(lp_id));
                }
                memcpy(lookup_ids[id_count++].b, DatumGetPointer(id), sizeof(lp_id));
            }
        } else {
            Oid partition = lp_pg_enrichment_partition(target, key, pd, id);
            hash_search(touched, &partition, HASH_ENTER, NULL);
        }
        ExecClearTuple(slot);
    }
    ExecDropSingleTupleTableSlot(slot);
    table_endscan(scan);
    if (id_count > 0) {
        int16 *tiers = palloc(id_count * sizeof(int16));
        lp_pg_lookup_entity_tiers(lookup_ids, id_count, tiers);
        for (size_t i = 0; i < id_count; i++) {
            if (tiers[i] < 0) continue;
            Oid partition = lp_pg_enrichment_partition(target, key, pd, Int16GetDatum(tiers[i]));
            hash_search(touched, &partition, HASH_ENTER, NULL);
        }
        pfree(tiers);
        pfree(lookup_ids);
    } else if (lookup_ids) {
        pfree(lookup_ids);
    }

    int count = hash_get_num_entries(touched), at = 0;
    Datum *values = palloc(sizeof(Datum) * Max(count, 1));
    HASH_SEQ_STATUS entries;
    hash_seq_init(&entries, touched);
    Oid *partition;
    while ((partition = hash_seq_search(&entries))) values[at++] = ObjectIdGetDatum(*partition);
    hash_destroy(touched);
    table_close(parent, NoLock);
    table_close(stage, NoLock);
    ArrayType *ids = construct_array(values, count, OIDOID, sizeof(Oid), true, TYPALIGN_INT);
    pfree(values);
    return ids;
}

int64 lp_pg_enr_clean_partition_oid_list(const Oid *part_oids, int n, bool over_limit_only)
{
    Oid parent_oid = resolve_physicality_parent();
    Oid entity_oid = over_limit_only ? lp_pg_relation("entity") : InvalidOid;
    const Oid *entity_parts = NULL;
    int nentities = over_limit_only ? lp_pg_canonical_partitions("entity", &entity_parts, NULL, NULL, NULL) : 0;
    const Oid *parts = NULL;
    int nparts = lp_pg_canonical_partitions("physicality", &parts, NULL, NULL, NULL);
    HASHCTL control = {.keysize = sizeof(Oid), .entrysize = sizeof(Oid)};
    HTAB *allowed = hash_create("Native maintenance partitions", Max(nparts, 1), &control, HASH_ELEM | HASH_BLOBS);
    for (int i = 0; i < nparts; i++) hash_search(allowed, &parts[i], HASH_ENTER, NULL);
    for (int i = 0; i < nentities; i++) hash_search(allowed, &entity_parts[i], HASH_ENTER, NULL);
    for (int i = 0; i < n; i++) {
        if (!OidIsValid(part_oids[i]) || !hash_search(allowed, &part_oids[i], HASH_FIND, NULL))
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("laplace_clean_partitions requires Native physicality partitions")));
    }
    hash_destroy(allowed);

    Oid uid = GetUserId();
    int64 cleaned = 0;
    for (int i = 0; i < n; i++) {
        Oid poid = part_oids[i];
        Oid owner_parent = parent_oid;
        for (int j = 0; j < nentities; j++)
            if (entity_parts[j] == poid) { owner_parent = entity_oid; break; }
        Relation part = table_open(poid, AccessShareLock);
        List *idxs = RelationGetIndexList(part);
        table_close(part, NoLock);

        Oid *gin_oids = palloc((Size)Max(list_length(idxs), 1) * sizeof(Oid));
        int ngins = 0;
        ListCell *lc;
        foreach(lc, idxs) {
            Oid ioid = lfirst_oid(lc);
            Relation idx = index_open(ioid, AccessShareLock);
            if (idx->rd_rel->relam == GIN_AM_OID && idx->rd_index && idx->rd_index->indislive) {
                bool drain = !over_limit_only;
                if (over_limit_only) {
                    GinStatsData stats;
                    ginGetStats(idx, &stats);
                    drain = (int64)stats.nPendingPages * BLCKSZ > (int64)GinGetPendingListCleanupSize(idx) * 1024;
                }
                if (drain) gin_oids[ngins++] = ioid;
            }
            index_close(idx, NoLock);
        }
        list_free(idxs);
        if (ngins > 1) lp_sort(gin_oids, (size_t)ngins, sizeof(Oid), lp_pg_enr_oid_cmp);
        for (int j = 0; j < ngins; j++)
            cleaned += clean_gin_index_oid(gin_oids[j], poid, owner_parent, uid);
        pfree(gin_oids);
    }
    return cleaned;
}

static int64 clean_partition_ids(ArrayType *ids)
{
    int cap = ArrayGetNItems(ARR_NDIM(ids), ARR_DIMS(ids));
    Oid *oids = palloc((Size)Max(cap, 1) * sizeof(Oid));
    int n = 0;
    ArrayIterator it = array_create_iterator(ids, 0, NULL);
    Datum item; bool missing;
    while (array_iterate(it, &item, &missing)) {
        if (missing) ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("laplace_clean_partitions requires Native physicality partitions")));
        oids[n++] = DatumGetObjectId(item);
    }
    array_free_iterator(it);
    int64 cleaned = lp_pg_enr_clean_partition_oid_list(oids, n, false);
    pfree(oids);
    return cleaned;
}

PG_FUNCTION_INFO_V1(laplace_stage_partitions);
Datum laplace_stage_partitions(PG_FUNCTION_ARGS)
{
    PG_RETURN_ARRAYTYPE_P(stage_partition_ids(PG_GETARG_OID(0)));
}

PG_FUNCTION_INFO_V1(laplace_clean_partitions);
Datum laplace_clean_partitions(PG_FUNCTION_ARGS)
{
    PG_RETURN_INT64(clean_partition_ids(PG_GETARG_ARRAYTYPE_P(0)));
}

PG_FUNCTION_INFO_V1(laplace_clean_stage);
Datum laplace_clean_stage(PG_FUNCTION_ARGS)
{
    ArrayType *ids = stage_partition_ids(PG_GETARG_OID(0));
    int64 cleaned = clean_partition_ids(ids);
    pfree(ids);
    PG_RETURN_INT64(cleaned);
}

typedef struct {
    Oid indexrelid;
    int64 pending_pages;
} PendingGinRow;

static int pending_gin_cmp(const void *a, const void *b)
{
    const PendingGinRow *x = a, *y = b;
    if (x->pending_pages != y->pending_pages)
        return x->pending_pages > y->pending_pages ? -1 : 1;
    return (x->indexrelid > y->indexrelid) - (x->indexrelid < y->indexrelid);
}

PG_FUNCTION_INFO_V1(laplace_pending_gin_indexes);
Datum laplace_pending_gin_indexes(PG_FUNCTION_ARGS)
{
    TupleDesc descriptor;
    Tuplestorestate *output = set_begin(fcinfo, "laplace_pending_gin_indexes", &descriptor);
    ArrayType *ids = PG_GETARG_ARRAYTYPE_P(0);
    int32 min_pages = PG_GETARG_INT32(1);
    if (min_pages < 0) min_pages = 0;

    const Oid *canon_parts = NULL;
    int ncanon = lp_pg_canonical_partitions("physicality", &canon_parts, NULL, NULL, NULL);
    HASHCTL control = {.keysize = sizeof(Oid), .entrysize = sizeof(Oid)};
    HTAB *allowed = hash_create("Native pending GIN partitions", Max(ncanon, 1), &control, HASH_ELEM | HASH_BLOBS);
    for (int i = 0; i < ncanon; i++) hash_search(allowed, &canon_parts[i], HASH_ENTER, NULL);

    int cap = ArrayGetNItems(ARR_NDIM(ids), ARR_DIMS(ids));
    Oid *part_oids = palloc((Size)Max(cap, 1) * sizeof(Oid));
    int nparts = 0;
    ArrayIterator it = array_create_iterator(ids, 0, NULL);
    Datum item; bool missing;
    while (array_iterate(it, &item, &missing)) {
        if (missing)
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("laplace_pending_gin_indexes requires Native physicality partitions")));
        Oid poid = DatumGetObjectId(item);
        if (!OidIsValid(poid) || !hash_search(allowed, &poid, HASH_FIND, NULL))
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("laplace_pending_gin_indexes requires Native physicality partitions")));
        part_oids[nparts++] = poid;
    }
    array_free_iterator(it);
    hash_destroy(allowed);

    if (nparts > 1) {
        lp_sort(part_oids, (size_t)nparts, sizeof(Oid), lp_pg_enr_oid_cmp);
        int uniq = 0;
        for (int i = 0; i < nparts; i++)
            if (!i || part_oids[i] != part_oids[i - 1]) part_oids[uniq++] = part_oids[i];
        nparts = uniq;
    }

    size_t row_cap = (size_t)Max(nparts * 2, 8), nrows = 0;
    PendingGinRow *rows = palloc(row_cap * sizeof(PendingGinRow));
    for (int i = 0; i < nparts; i++) {
        CHECK_FOR_INTERRUPTS();
        Relation part = table_open(part_oids[i], AccessShareLock);
        List *idxs = RelationGetIndexList(part);
        table_close(part, NoLock);
        ListCell *lc;
        foreach(lc, idxs) {
            Oid ioid = lfirst_oid(lc);
            Relation idx = index_open(ioid, AccessShareLock);
            if (idx->rd_rel->relam == GIN_AM_OID && idx->rd_index &&
                idx->rd_index->indislive && idx->rd_index->indisready &&
                RelationGetNumberOfBlocks(idx) > GIN_METAPAGE_BLKNO) {
                GinStatsData stats = {0};
                ginGetStats(idx, &stats);
                if ((int64)stats.nPendingPages >= (int64)min_pages) {
                    if (nrows == row_cap) {
                        row_cap *= 2;
                        rows = repalloc(rows, row_cap * sizeof(PendingGinRow));
                    }
                    rows[nrows++] = (PendingGinRow){.indexrelid = ioid, .pending_pages = (int64)stats.nPendingPages};
                }
            }
            index_close(idx, NoLock);
        }
        list_free(idxs);
    }
    pfree(part_oids);

    if (nrows > 1) lp_sort(rows, nrows, sizeof(PendingGinRow), pending_gin_cmp);
    for (size_t i = 0; i < nrows; i++) {
        Datum vals[2] = { ObjectIdGetDatum(rows[i].indexrelid), Int64GetDatum(rows[i].pending_pages) };
        bool nulls[2] = { false, false };
        tuplestore_putvalues(output, descriptor, vals, nulls);
    }
    pfree(rows);
    PG_RETURN_NULL();
}
