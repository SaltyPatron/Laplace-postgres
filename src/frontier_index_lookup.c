/* ID-addressed witness, presence, coordinate, tier, metadata, standing, and
 * attestation primary-key frontier lookups. */
#include "frontier_index_internal.h"
#include "frontier_visibility.h"

static bool witness_read_slot(TupleTableSlot *slot, AttrNumber ac, AttrNumber al, AttrNumber at, WitnessPick *out)
{
    bool nc = true, nl = true, nt = true;
    Datum dc = slot_getattr(slot, ac, &nc);
    Datum dl = slot_getattr(slot, al, &nl);
    Datum dt = slot_getattr(slot, at, &nt);
    if (nc || nt)
        ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION), errmsg("Native witness frontier: null witness metadata")));
    memcpy(out->id.b, DatumGetPointer(dc), sizeof(lp_id));
    out->has_lineage = !nl;
    if (!nl) memcpy(out->lineage.b, DatumGetPointer(dl), sizeof(lp_id));
    else memset(out->lineage.b, 0, sizeof(lp_id));
    out->trust = DatumGetFloat8(dt);
    out->present = true;
    return true;
}

void lp_pg_lookup_witnesses(const lp_id *ids, size_t count, bool lineage, lp_pg_witness_visit visit, void *context)
{
    if (!count) return;
    Oid target = lp_pg_relation("attestation");
    const char *selected[] = {"claim", "witness", "trust", "lineage"};
    const char *column;
    Relation parent = lp_pg_read_parent(target, &column, selected, lineage ? 4 : 3);
    Oid native_id = get_atttype(target, get_attnum(target, "claim"));
    PartitionKey pkey = RelationGetPartitionKey(parent);
    PartitionDesc pdesc = pkey ? RelationGetPartitionDesc(parent, true) : NULL;

    if (count > MaxAllocHugeSize / sizeof(PresenceKey))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("Native witness frontier exceeds addressable memory")));
    PresenceKey *keys = palloc_extended(count * sizeof(*keys), MCXT_ALLOC_HUGE);
    for (size_t i = 0; i < count; i++)
        keys[i] = (PresenceKey){
            .partition = lp_pg_enrichment_partition(target, pkey, pdesc, PointerGetDatum(&ids[i])),
            .id = ids[i], .ordinal = 0
        };
    table_close(parent, NoLock);

    lp_sort(keys, count, sizeof(*keys), lp_pg_fi_presence_order);
    size_t nuniq = 0;
    for (size_t i = 0; i < count; i++)
        if (nuniq == 0 || !lp_id_eq(&keys[nuniq - 1].id, &keys[i].id))
            keys[nuniq++] = keys[i];

    const Oid *parts = NULL, *aux = NULL;
    int nparts = lp_pg_canonical_partitions("attestation", &parts, NULL, &aux, NULL);
    Snapshot snap = GetActiveSnapshot();
    size_t array_ids = Min((MaxAllocSize - ARR_OVERHEAD_NONULLS(1)) / sizeof(lp_id), (size_t)65536u);

    for (size_t pbegin = 0; pbegin < nuniq;) {
        CHECK_FOR_INTERRUPTS();
        size_t pend = pbegin + 1;
        while (pend < nuniq && keys[pend].partition == keys[pbegin].partition) pend++;

        Oid partOid = keys[pbegin].partition;
        Oid auxOid = InvalidOid;
        for (int p = 0; p < nparts; p++) if (parts[p] == partOid) { auxOid = aux[p]; break; }
        if (!OidIsValid(auxOid))
            ereport(ERROR, (errmsg("Native witness frontier: attestation partition missing attestation_witness_reg index")));
        Relation part = table_open(partOid, AccessShareLock);
        Relation idx = index_open(auxOid, AccessShareLock);
        AttrNumber ac = get_attnum(partOid, "claim"), al = get_attnum(partOid, "lineage"), at = get_attnum(partOid, "trust");
        Oid eq_op = get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
        RegProcedure eq_fn = get_opcode(eq_op);
        IndexScanDesc scan = index_beginscan(part, idx, snap, NULL, 1, 0);
        TupleTableSlot *slot = table_slot_create(part, NULL);

        for (size_t begin = pbegin; begin < pend;) {
            CHECK_FOR_INTERRUPTS();
            size_t end = Min(begin + array_ids, pend);
            lp_pg_fi_read_ahead(idx, keys + begin, NULL, end - begin);
            Datum *vals = palloc((Size)(end - begin) * sizeof(Datum));
            for (size_t i = begin; i < end; i++) vals[i - begin] = PointerGetDatum(&keys[i].id);
            ArrayType *wanted = construct_array(vals, (int)(end - begin), native_id, sizeof(lp_id), false, TYPALIGN_CHAR);
            pfree(vals);

            ScanKeyData sk;
            ScanKeyEntryInitialize(&sk, SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                idx->rd_indcollation[0], eq_fn, PointerGetDatum(wanted));
            index_rescan(scan, &sk, 1, NULL, 0);
            while (index_getnext_slot(scan, ForwardScanDirection, slot)) {
                CHECK_FOR_INTERRUPTS();
                WitnessPick reg;
                witness_read_slot(slot, ac, al, at, &reg);
                visit(&reg.id, (lineage && reg.has_lineage) ? &reg.lineage : NULL, reg.trust, context);
                ExecClearTuple(slot);
            }
            pfree(wanted);
            begin = end;
        }
        ExecDropSingleTupleTableSlot(slot); index_endscan(scan);
        index_close(idx, NoLock); table_close(part, NoLock);
        pbegin = pend;
    }
    pfree(keys);
}

static int partition_presence_order(const void *a, const void *b)
{
    const PresenceKey *x = a, *y = b;
    if (x->partition != y->partition) return x->partition < y->partition ? -1 : 1;
    int compare = memcmp(x->id.b, y->id.b, sizeof(lp_id));
    return compare ? compare : (x->ordinal > y->ordinal) - (x->ordinal < y->ordinal);
}

static void scan_one_partition_sorted_keys(Relation parent, const char *column, Oid part_oid, Oid pk_oid, Oid native_id,
                                           PresenceKey *keys, size_t count, bool need_slot, const int16 *tier,
                                           NativeKeyVisit visit, void *context)
{
    if (!count) return;
    Relation table = table_open(part_oid, AccessShareLock);
    if (RelationGetNumberOfBlocks(table) == 0) { table_close(table, NoLock); return; }
    typedef struct { size_t begin, end; } UniqueSpan;
    UniqueSpan *spans = palloc_extended(count * sizeof(*spans), MCXT_ALLOC_HUGE);
    lp_id *unique_ids = palloc_extended(count * sizeof(lp_id), MCXT_ALLOC_HUGE);
    size_t nu = 0;
    for (size_t i = 0; i < count;) {
        size_t j = i + 1;
        while (j < count && lp_id_eq(&keys[j].id, &keys[i].id)) j++;
        spans[nu] = (UniqueSpan){i, j};
        unique_ids[nu] = keys[i].id;
        nu++;
        i = j;
    }
    size_t array_ids = Min((MaxAllocSize - ARR_OVERHEAD_NONULLS(1)) / sizeof(lp_id), (size_t)65536u);
    AttrNumber stored_attribute = get_attnum(part_oid, column);
    TupleConversionMap *conversion = lp_pg_tuple_conversion(RelationGetDescr(table), RelationGetDescr(parent));
    TupleTableSlot *projected = conversion ? MakeSingleTupleTableSlot(RelationGetDescr(parent), &TTSOpsVirtual) : NULL;
    Oid primary = pk_oid;
    if (!OidIsValid(primary)) primary = lp_pg_fi_find_unique_col_btree(table, stored_attribute);
    if (!OidIsValid(primary)) primary = RelationGetPrimaryKeyIndex(table, false);
    if (!OidIsValid(primary)) ereport(ERROR, (errmsg("Native ID reader: relation partition has no unique ID index")));
    Relation index = index_open(primary, AccessShareLock);
    Oid equality = get_opfamily_member(index->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
    /* A partition range only selects a relation. The shared upper
     * partition contains multiple tiers, so bind the exact second key
     * for the whole ID array. Older ID-only indexes need a heap recheck. */
    AttrNumber tier_att=tier ? get_attnum(part_oid,"tier") : InvalidAttrNumber;
    if (tier && tier_att==InvalidAttrNumber) elog(ERROR,"Missing tier on partition %u",part_oid);
    bool tier_key=tier && index->rd_index->indnkeyatts>1 && index->rd_index->indkey.values[1]==tier_att;
    bool recheck=tier && !tier_key;
    int nkeys=tier_key ? 2 : 1;
    bool index_only = !need_slot && !recheck && index_can_return(index, 1);
    TupleTableSlot *slot = table_slot_create(table, NULL);
    PgVisibilityPins vmbuffer = lp_pg_vm_pins(table,index_only && nu>1);
    Snapshot snap = GetActiveSnapshot();
    IndexScanDesc scan = index_beginscan(table, index, snap, NULL, nkeys, 0);
    if (index_only) scan->xs_want_itup = true;

    PG_TRY(); {
        for (size_t c0 = 0; c0 < nu;) {
            CHECK_FOR_INTERRUPTS();
            size_t c1 = Min(nu, c0 + array_ids);
            lp_pg_fi_read_ahead(index, NULL, unique_ids + c0, c1 - c0);
            Datum *values = palloc((Size)(c1 - c0) * sizeof(Datum));
            for (size_t i = c0; i < c1; i++) values[i - c0] = PointerGetDatum(&unique_ids[i]);
            ArrayType *wanted = construct_array(values, (int)(c1 - c0), native_id, sizeof(lp_id), false, TYPALIGN_CHAR);
            pfree(values);
            ScanKeyData scan_key[2];
            ScanKeyEntryInitialize(scan_key, SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                index->rd_indcollation[0], get_opcode(equality), PointerGetDatum(wanted));
            if (tier_key) {
                Oid eq=get_opfamily_member(index->rd_opfamily[1],INT2OID,INT2OID,BTEqualStrategyNumber);
                ScanKeyEntryInitialize(scan_key+1,0,2,BTEqualStrategyNumber,INT2OID,
                    index->rd_indcollation[1],get_opcode(eq),Int16GetDatum(*tier));
            }
            index_rescan(scan, scan_key, nkeys, NULL, 0);
            size_t at = c0;
            if (index_only) {
                ItemPointer tid;
                while ((tid = index_getnext_tid(scan, ForwardScanDirection)) != NULL) {
                    CHECK_FOR_INTERRUPTS();
                    if (!lp_pg_vm_visible(table, ItemPointerGetBlockNumber(tid), &vmbuffer)) {
                        if (!index_fetch_heap(scan, slot)) continue;
                        ExecClearTuple(slot);
                    }
                    bool missing = false;
                    Datum found = index_getattr(scan->xs_itup, 1, scan->xs_itupdesc, &missing);
                    if (missing) ereport(ERROR, (errmsg("Native ID reader: null primary ID")));
                    const lp_id *id = (const lp_id *)DatumGetPointer(found);
                    while (at < c1 && memcmp(unique_ids[at].b, id->b, sizeof(lp_id)) < 0) at++;
                    if (at < c1 && lp_id_eq(&unique_ids[at], id)) {
                        for (size_t k = spans[at].begin; k < spans[at].end; k++)
                            visit(NULL, &keys[k], context);
                    }
                }
            } else {
                while (index_getnext_slot(scan, ForwardScanDirection, slot)) {
                    CHECK_FOR_INTERRUPTS(); bool missing;
                    if (recheck) {
                        Datum actual=slot_getattr(slot,tier_att,&missing);
                        if (missing || DatumGetInt16(actual)!=*tier) { ExecClearTuple(slot); continue; }
                    }
                    Datum found = slot_getattr(slot, stored_attribute, &missing);
                    if (missing) ereport(ERROR, (errmsg("Native ID reader: null primary ID")));
                    const lp_id *id = (const lp_id *)DatumGetPointer(found);
                    TupleTableSlot *row = conversion ? execute_attr_map_slot(conversion->attrMap, slot, projected) : slot;
                    while (at < c1 && memcmp(unique_ids[at].b, id->b, sizeof(lp_id)) < 0) at++;
                    if (at < c1 && lp_id_eq(&unique_ids[at], id)) {
                        for (size_t k = spans[at].begin; k < spans[at].end; k++)
                            visit(row, &keys[k], context);
                    }
                    if (projected) ExecClearTuple(projected);
                    ExecClearTuple(slot);
                }
            }
            pfree(wanted);
            c0 = c1;
        }
    } PG_FINALLY(); {
        index_endscan(scan);
        lp_pg_vm_end(&vmbuffer);
        ExecDropSingleTupleTableSlot(slot);
        if (projected) { ExecDropSingleTupleTableSlot(projected); free_conversion_map(conversion); }
        index_close(index, NoLock);
        table_close(table, NoLock);
        pfree(spans); pfree(unique_ids);
    } PG_END_TRY();
}

static void present_bitmap_row(TupleTableSlot *slot, const PresenceKey *key, void *context)
{
    (void)slot;
    ((bool *)context)[key->ordinal - 1] = true;
}

void lp_pg_present(const lp_id *ids, size_t count, bool *present)
{
    if (!count) return;
    size_t wanted = 0;
    for (size_t i = 0; i < count; i++) wanted += !present[i];
    if (!wanted) return;
    if (wanted > MaxAllocHugeSize / sizeof(PresenceKey))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("Native presence frontier exceeds addressable memory")));
    PresenceKey *keys = palloc_extended(sizeof(*keys) * wanted, MCXT_ALLOC_HUGE);
    size_t at = 0;
    for (size_t i = 0; i < count; i++) if (!present[i]) keys[at++] = (PresenceKey){.id = ids[i], .ordinal = (int64)i + 1};
    const char *column; Relation parent = lp_pg_presence_parent(lp_pg_relation("entity"), &column, 1);
    lp_pg_fi_indexed_keys_until(parent, column, keys, wanted, present_bitmap_row, present, NULL, true);
    pfree(keys); table_close(parent, NoLock);
}

void lp_pg_present_tiers(const lp_id *ids, const int16 *tiers, size_t count, bool *present)
{
    if (!count) return;
    if (!tiers) { lp_pg_present(ids, count, present); return; }
    size_t wanted = 0;
    for (size_t i = 0; i < count; i++) wanted += !present[i];
    if (!wanted) return;
    if (wanted > MaxAllocHugeSize / sizeof(PresenceKey))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("Native presence frontier exceeds addressable memory")));
    const char *column; Oid target = lp_pg_relation("entity");
    Relation parent = lp_pg_presence_parent(target, &column, 1);
    AttrNumber tier_att = get_attnum(target, "tier");
    PartitionKey pkey = RelationGetPartitionKey(parent);
    bool by_tier = (pkey && pkey->strategy == PARTITION_STRATEGY_RANGE && pkey->partnatts == 1 &&
                    tier_att != InvalidAttrNumber && pkey->partattrs[0] == tier_att);
    if (!by_tier) {
        PresenceKey *keys = palloc_extended(sizeof(*keys) * wanted, MCXT_ALLOC_HUGE);
        size_t at = 0;
        for (size_t i = 0; i < count; i++) if (!present[i]) keys[at++] = (PresenceKey){.id = ids[i], .ordinal = (int64)i + 1};
        lp_pg_fi_indexed_keys_until(parent, column, keys, wanted, present_bitmap_row, present, NULL, true);
        pfree(keys); table_close(parent, NoLock);
        return;
    }
    const Oid *parts = NULL, *pks = NULL;
    const int16 *min_t = NULL, *max_t = NULL;
    int nparts = lp_pg_canonical_partitions("entity", &parts, &pks, NULL, NULL);
    (void)lp_pg_canonical_tier_bounds("entity", &min_t, &max_t);
    Oid native_id = get_atttype(target, get_attnum(target, column));
    PresenceKey *keys = palloc_extended(sizeof(*keys) * wanted, MCXT_ALLOC_HUGE);
    size_t at = 0;
    for (size_t i = 0; i < count; i++) {
        if (present[i]) continue;
        int16 t = tiers[i];
        Oid part_oid = InvalidOid;
        for (int p = 0; p < nparts; p++) {
            if (t >= min_t[p] && t <= max_t[p]) { part_oid = parts[p]; break; }
        }
        if (OidIsValid(part_oid))
            keys[at++] = (PresenceKey){.partition = part_oid, .id = ids[i], .ordinal = (int64)i + 1};
    }
    if (at > 0) {
        lp_sort(keys, at, sizeof(*keys), partition_presence_order);
        for (size_t begin = 0; begin < at;) {
            size_t end = begin + 1;
            while (end < at && keys[end].partition == keys[begin].partition) end++;
            Oid part_oid = keys[begin].partition, pk_oid = InvalidOid;
            for (int p = 0; p < nparts; p++) if (parts[p] == part_oid) { pk_oid = pks[p]; break; }
            scan_one_partition_sorted_keys(parent, column, part_oid, pk_oid, native_id, keys + begin, end - begin, false, NULL, present_bitmap_row, present);
            begin = end;
        }
    }
    pfree(keys); table_close(parent, NoLock);
}

typedef struct {
    Oid partition;
    int16 tier;
    lp_id id;
    int64 ordinal;
} PhysPresenceKey;

static int phys_presence_order(const void *a, const void *b)
{
    const PhysPresenceKey *x = a, *y = b;
    if (x->partition != y->partition) return x->partition < y->partition ? -1 : 1;
    if (x->tier != y->tier) return x->tier < y->tier ? -1 : 1;
    int compare = memcmp(x->id.b, y->id.b, sizeof(lp_id));
    return compare ? compare : (x->ordinal > y->ordinal) - (x->ordinal < y->ordinal);
}

void lp_pg_present_physicality(const lp_id *ids, const int16 *tiers, size_t count, bool *present)
{
    if (!count || !tiers) return;
    size_t wanted = 0;
    for (size_t i = 0; i < count; i++) wanted += !present[i];
    if (!wanted) return;
    if (wanted > MaxAllocHugeSize / sizeof(PhysPresenceKey))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("Native physicality presence frontier exceeds addressable memory")));
    const char *pcol = NULL;
    Oid phys_target = lp_pg_relation("physicality");
    Relation phys_parent = lp_pg_presence_parent(phys_target, &pcol, 1);
    const Oid *parts = NULL, *pks = NULL;
    const int16 *min_t = NULL, *max_t = NULL;
    int nparts = lp_pg_canonical_partitions("physicality", &parts, &pks, NULL, NULL);
    (void)lp_pg_canonical_tier_bounds("physicality", &min_t, &max_t);
    Oid native_id = get_atttype(phys_target, get_attnum(phys_target, pcol));
    PhysPresenceKey *pkeys = palloc_extended(sizeof(*pkeys) * wanted, MCXT_ALLOC_HUGE);
    size_t at = 0;
    for (size_t i = 0; i < count; i++) {
        if (present[i]) continue;
        int16 t = tiers[i];
        Oid part_oid = InvalidOid;
        for (int p = 0; p < nparts; p++) {
            if (t >= min_t[p] && t <= max_t[p]) { part_oid = parts[p]; break; }
        }
        if (OidIsValid(part_oid))
            pkeys[at++] = (PhysPresenceKey){.partition = part_oid, .tier = t, .id = ids[i], .ordinal = (int64)i + 1};
    }
    if (at > 0) {
        lp_sort(pkeys, at, sizeof(*pkeys), phys_presence_order);
        PresenceKey *gkeys = palloc_extended(sizeof(*gkeys) * at, MCXT_ALLOC_HUGE);
        for (size_t begin = 0; begin < at;) {
            size_t end = begin + 1;
            while (end < at && pkeys[end].partition == pkeys[begin].partition &&
                   pkeys[end].tier == pkeys[begin].tier) end++;
            Oid part_oid = pkeys[begin].partition, pk_oid = InvalidOid;
            for (int p = 0; p < nparts; p++) if (parts[p] == part_oid) { pk_oid = pks[p]; break; }
            int16 cur_tier = pkeys[begin].tier;
            size_t gn = end - begin;
            for (size_t k = 0; k < gn; k++)
                gkeys[k] = (PresenceKey){.partition = part_oid, .id = pkeys[begin + k].id, .ordinal = pkeys[begin + k].ordinal};
            scan_one_partition_sorted_keys(phys_parent, pcol, part_oid, pk_oid, native_id,
                                           gkeys, gn, false, &cur_tier, present_bitmap_row, present);
            begin = end;
        }
        pfree(gkeys);
    }
    pfree(pkeys);
    table_close(phys_parent, NoLock);
}

PG_FUNCTION_INFO_V1(laplace_present_ids);
Datum laplace_present_ids(PG_FUNCTION_ARGS)
{
    TupleDesc descriptor; Tuplestorestate *output = set_begin(fcinfo, "laplace_present_ids", &descriptor);
    int count; lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &count);
    if (!count) { pfree(ids); PG_RETURN_NULL(); }
    const char *column;
    Relation parent = lp_pg_presence_parent(lp_pg_relation("entity"), &column, 1);
    PresenceKey *keys = palloc_extended((Size)count * sizeof(*keys), MCXT_ALLOC_HUGE);
    for (int i = 0; i < count; i++) keys[i] = (PresenceKey){.id = ids[i], .ordinal = i + 1};
    lp_pg_presence_keys(fcinfo, output, descriptor, parent, column, keys, count);
    pfree(keys); pfree(ids); table_close(parent, NoLock); PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(laplace_present_ids_tier);
Datum laplace_present_ids_tier(PG_FUNCTION_ARGS)
{
    TupleDesc descriptor; Tuplestorestate *output = set_begin(fcinfo, "laplace_present_ids_tier", &descriptor);
    int count; lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &count);
    int16 target_tier = PG_GETARG_INT16(1);
    if (!count) { pfree(ids); PG_RETURN_NULL(); }
    const char *column; Oid target = lp_pg_relation("entity");
    Relation parent = lp_pg_presence_parent(target, &column, 1);
    PresenceKey *keys = palloc_extended((Size)count * sizeof(*keys), MCXT_ALLOC_HUGE);
    for (int i = 0; i < count; i++) keys[i] = (PresenceKey){.id = ids[i], .ordinal = i + 1};
    AttrNumber tier_att = get_attnum(target, "tier");
    PartitionKey pkey = RelationGetPartitionKey(parent);
    bool by_tier = (pkey && pkey->strategy == PARTITION_STRATEGY_RANGE && pkey->partnatts == 1 &&
                    tier_att != InvalidAttrNumber && pkey->partattrs[0] == tier_att);
    if (!by_tier) {
        if (target_tier == 0) {
            const lp_tier0_record *t0 = lp_pg_tier0();
            int n0 = 0;
            for (int i = 0; i < count; i++) {
                if (lp_tier0_codepoint(t0, &keys[i].id) >= 0) keys[n0++] = keys[i];
            }
            if (n0 > 0) lp_pg_presence_keys(fcinfo, output, descriptor, parent, column, keys, n0);
        } else if (target_tier > 0) {
            /* The partition narrows the search. Its composite key proves membership. */
            const char *pcol = NULL;
            Oid phys_target = lp_pg_relation("physicality");
            Relation phys_parent = lp_pg_presence_parent(phys_target, &pcol, 1);
            const Oid *parts = NULL, *pks = NULL;
            const int16 *min_t = NULL, *max_t = NULL;
            int nparts = lp_pg_canonical_partitions("physicality", &parts, &pks, NULL, NULL);
            (void)lp_pg_canonical_tier_bounds("physicality", &min_t, &max_t);
            int match = -1;
            for (int p = 0; p < nparts; p++) if (target_tier >= min_t[p] && target_tier <= max_t[p]) { match = p; break; }
            if (match >= 0) {
                Oid native_id = get_atttype(phys_target, get_attnum(phys_target, pcol));
                lp_sort(keys, (size_t)count, sizeof(*keys), lp_pg_fi_presence_order);
                PresenceOutput out = {fcinfo, output, descriptor};
                scan_one_partition_sorted_keys(phys_parent, pcol, parts[match], pks[match], native_id, keys, (size_t)count, false, &target_tier, lp_pg_fi_presence_visit, &out);
            }
            table_close(phys_parent, NoLock);
        }
    } else {
        const Oid *parts = NULL, *pks = NULL;
        const int16 *min_t = NULL, *max_t = NULL;
        int nparts = lp_pg_canonical_partitions("entity", &parts, &pks, NULL, NULL);
        (void)lp_pg_canonical_tier_bounds("entity", &min_t, &max_t);
        int match = -1;
        for (int p = 0; p < nparts; p++) if (target_tier >= min_t[p] && target_tier <= max_t[p]) { match = p; break; }
        if (match >= 0) {
            Oid native_id = get_atttype(target, get_attnum(target, column));
            lp_sort(keys, (size_t)count, sizeof(*keys), lp_pg_fi_presence_order);
            PresenceOutput out = {fcinfo, output, descriptor};
            scan_one_partition_sorted_keys(parent, column, parts[match], pks[match], native_id, keys, (size_t)count, false, &target_tier, lp_pg_fi_presence_visit, &out);
        }
    }
    pfree(keys); pfree(ids); table_close(parent, NoLock); PG_RETURN_NULL();
}

static void witness_trust_emit(const lp_id *id, const lp_id *lineage, double trust, void *context)
{
    PresenceOutput *out = context;
    Datum v[3] = {id_datum(id), lineage ? id_datum(lineage) : (Datum)0, Float8GetDatum(trust)};
    bool n[3] = {false, lineage == NULL, false};
    set_put(out->fcinfo, out->output, out->descriptor, v, n);
    pfree(DatumGetPointer(v[0]));
    if (lineage) pfree(DatumGetPointer(v[1]));
}

void lp_pg_scan_all_witnesses(lp_pg_witness_visit visit, void *context)
{
    if (!visit) return;
    Oid target = lp_pg_relation("attestation");
    const char *selected[] = {"claim", "witness", "lineage", "trust"};
    const char *column;
    Relation parent = lp_pg_read_parent(target, &column, selected, 4);
    table_close(parent, NoLock);

    const Oid *parts = NULL, *aux = NULL;
    int nparts = lp_pg_canonical_partitions("attestation", &parts, NULL, &aux, NULL);
    Snapshot snap = GetActiveSnapshot();
    for (int p = 0; p < nparts; p++) {
        CHECK_FOR_INTERRUPTS();
        if (!OidIsValid(aux[p]))
            ereport(ERROR, (errmsg("laplace_witness_trust: missing attestation_witness_reg index")));
        Relation part = table_open(parts[p], AccessShareLock);
        Relation idx = index_open(aux[p], AccessShareLock);
        AttrNumber ac = get_attnum(parts[p], "claim");
        AttrNumber al = get_attnum(parts[p], "lineage");
        AttrNumber at = get_attnum(parts[p], "trust");
        TupleTableSlot *slot = table_slot_create(part, NULL);
        IndexScanDesc scan = index_beginscan(part, idx, snap, NULL, 0, 0);
        index_rescan(scan, NULL, 0, NULL, 0);
        while (index_getnext_slot(scan, ForwardScanDirection, slot)) {
            CHECK_FOR_INTERRUPTS();
            WitnessPick reg;
            witness_read_slot(slot, ac, al, at, &reg);
            visit(&reg.id, reg.has_lineage ? &reg.lineage : NULL, reg.trust, context);
            ExecClearTuple(slot);
        }
        index_endscan(scan);
        ExecDropSingleTupleTableSlot(slot);
        index_close(idx, NoLock);
        table_close(part, NoLock);
    }
}

PG_FUNCTION_INFO_V1(laplace_witness_trust);
Datum laplace_witness_trust(PG_FUNCTION_ARGS)
{
    PresenceOutput out = {.fcinfo = fcinfo};
    out.output = set_begin(fcinfo, "laplace_witness_trust", &out.descriptor);
    if (PG_NARGS() > 0 && !PG_ARGISNULL(0)) {
        int count; lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &count);
        if (count > 0) lp_pg_lookup_witnesses(ids, (size_t)count, true, witness_trust_emit, &out);
        pfree(ids);
        return (Datum)0;
    }
    lp_pg_scan_all_witnesses(witness_trust_emit, &out);
    return (Datum)0;
}

typedef struct {
    lp_pg_entity_coord_visit visit;
    void *context;
    AttrNumber a_tier, a_coord, a_hilbert;
    const int16 *synth_tiers;
    MemoryContext tuple_context;
} EntityCoordRead;

static void entity_coord_visit(TupleTableSlot *slot, const PresenceKey *key, void *context)
{
    EntityCoordRead *read = context;
    bool nt = false, nc = false, nh = false;
    int16 tier = -1;
    if (read->a_tier != InvalidAttrNumber) {
        Datum dt = slot_getattr(slot, read->a_tier, &nt);
        if (nt) ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION), errmsg("Native entity coord lookup: null column")));
        tier = DatumGetInt16(dt);
    } else if (read->synth_tiers) {
        tier = read->synth_tiers[key->ordinal - 1];
    }
    Datum dc = slot_getattr(slot, read->a_coord, &nc);
    Datum dh = slot_getattr(slot, read->a_hilbert, &nh);
    if (nc || nh) ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION), errmsg("Native entity coord lookup: null column")));
    MemoryContext prev = MemoryContextSwitchTo(read->tuple_context);
    read->visit(key->ordinal - 1, &key->id, tier, dc, DatumGetInt64(dh), read->context);
    MemoryContextSwitchTo(prev);
    MemoryContextReset(read->tuple_context);
}

const lp_tier0_record *lp_pg_atom_point(const lp_tier0_record *floor, const lp_id *id, double point[4])
{
    const lp_tier0_record *atom = lp_tier0_find(floor, id);
    if (atom) {
        lp_coord coord;
        memcpy(coord.m, atom->m, sizeof coord.m);
        lp_coord_xyzm(&coord, point);
    }
    return atom;
}

size_t lp_pg_curve_points(lp_idmap *coords, const lp_id *ids, size_t count, double *points)
{
    for (size_t i = 0; i < count; i++) {
        const PgCoord4 *point = lp_idmap_lookup(coords, &ids[i]);
        /* Skipping a missing vertex would invent an adjacency across the gap. */
        if (!point || !point->has) return 0;
        memcpy(points + 4 * i, point->x, sizeof point->x);
    }
    return count;
}

typedef struct { AttrNumber a_coord; lp_idmap *out; } FastCoord4Ctx;
static void collect_coord4_fast(TupleTableSlot *slot, const PresenceKey *key, void *context)
{
    FastCoord4Ctx *ctx = context;
    bool nc = true;
    Datum dc = slot_getattr(slot, ctx->a_coord, &nc);
    if (nc || !dc) return;
    PgCoord4 *c = lp_idmap_lookup(ctx->out, &key->id);
    if (!c) return;
    ScopedGeo g = geo_of(dc);
    if (g.p.n >= 1) { memcpy(c->x, xyzm(&g), sizeof c->x); c->has = true; }
}

void lp_pg_coords_load(lp_idmap *at)
{
    size_t n = lp_idmap_count(at);
    if (!n) return;
    const lp_tier0_record *floor = lp_pg_tier0();
    PresenceKey *keys = palloc_extended(sizeof(*keys) * n, MCXT_ALLOC_HUGE);
    size_t nr = 0;
    for (size_t i = 0; i < n; i++) {
        PgCoord4 *c = lp_idmap_at(at, i);
        if (c->has) continue;
        if (lp_pg_atom_point(floor, lp_idmap_key(at, i), c->x)) {
            c->has = true;
        } else {
            keys[nr] = (PresenceKey){.id = *lp_idmap_key(at, i), .ordinal = (int64)nr + 1};
            nr++;
        }
    }
    if (nr) {
        Oid target = lp_pg_relation("entity");
        const char *selected[] = {"id", "coord"};
        const char *column;
        Relation parent = lp_pg_read_parent(target, &column, selected, 2);
        FastCoord4Ctx ctx = {.a_coord = get_attnum(target, "coord"), .out = at};
        lp_pg_standing_keys(parent, column, keys, nr, collect_coord4_fast, &ctx);
        table_close(parent, NoLock);
    }
    pfree(keys);
}

void lp_pg_lookup_entity_coords_ex(const lp_id *ids, size_t count, bool want_tier, lp_pg_entity_coord_visit visit, void *context)
{
    if (!count) return;
    if (count > MaxAllocHugeSize / sizeof(PresenceKey))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("Native entity coord lookup exceeds addressable memory")));
    Oid target = lp_pg_relation("entity");
    AttrNumber a_tier = want_tier ? get_attnum(target, "tier") : InvalidAttrNumber;
    const char *selected_with_tier[] = {"id", "tier", "coord", "hilbert"};
    const char *selected_no_tier[] = {"id", "coord", "hilbert"};
    const char *column;
    Relation parent = lp_pg_read_parent(target, &column,
        a_tier != InvalidAttrNumber ? selected_with_tier : selected_no_tier,
        a_tier != InvalidAttrNumber ? 4 : 3);
    int16 *synth_tiers = NULL;
    if (want_tier && a_tier == InvalidAttrNumber)
        synth_tiers = palloc_extended(count * sizeof(int16), MCXT_ALLOC_HUGE);
    PresenceKey *keys = palloc_extended(count * sizeof(*keys), MCXT_ALLOC_HUGE);
    for (size_t i = 0; i < count; i++) keys[i] = (PresenceKey){.id = ids[i], .ordinal = (int64)i + 1};
    EntityCoordRead read = {
        .visit = visit, .context = context,
        .a_tier = a_tier, .a_coord = get_attnum(target, "coord"), .a_hilbert = get_attnum(target, "hilbert"),
        .synth_tiers = synth_tiers,
        .tuple_context = AllocSetContextCreate(CurrentMemoryContext, "Native entity coord tuple", ALLOCSET_DEFAULT_SIZES)
    };
    lp_pg_fi_entity_rows(parent, column, keys, count, synth_tiers, entity_coord_visit, &read);
    MemoryContextDelete(read.tuple_context); if (synth_tiers) pfree(synth_tiers); pfree(keys); table_close(parent, NoLock);
}

void lp_pg_lookup_entity_coords(const lp_id *ids, size_t count, lp_pg_entity_coord_visit visit, void *context)
{
    lp_pg_lookup_entity_coords_ex(ids, count, true, visit, context);
}

/* Materialize only the matched entity rows in bounded groups. Their tier is
 * zero when no path exists, without a second entity probe. */
typedef struct {
    int16 *tiers;
    PresenceKey *hits;
    MinimalTuple *rows;
    size_t count, capacity;
    TupleTableSlot *slot;
    NativeKeyVisit visit;
    void *context;
} EntityBatch;

static void emit_entity_batch(EntityBatch *batch)
{
    if (!batch->count) return;
    Oid target = lp_pg_relation("physicality");
    const char *cols[] = {"entity", "tier"}, *col;
    Relation paths = lp_pg_read_parent(target, &col, cols, 2);
    PresenceKey *lookup = palloc(batch->count * sizeof(*lookup));
    memcpy(lookup, batch->hits, batch->count * sizeof(*lookup));
    lp_pg_fi_match_tiers(paths, col, lookup, batch->count, -1, -1, batch->tiers, NULL);
    table_close(paths, NoLock);
    pfree(lookup);
    for (size_t i = 0; i < batch->count; i++) {
        PresenceKey *hit = batch->hits + i;
        if (batch->tiers[hit->ordinal - 1] < 0) batch->tiers[hit->ordinal - 1] = 0;
        ExecStoreMinimalTuple(batch->rows[i], batch->slot, true);
        batch->visit(batch->slot, hit, batch->context);
        ExecClearTuple(batch->slot);
    }
    batch->count = 0;
}

static void collect_entity_hit(TupleTableSlot *slot, const PresenceKey *key, void *context)
{
    EntityBatch *batch = context;
    batch->hits[batch->count] = (PresenceKey){.id=key->id, .ordinal=key->ordinal};
    batch->tiers[key->ordinal - 1] = -1;
    batch->rows[batch->count++] = ExecCopySlotMinimalTuple(slot);
    if (batch->count == batch->capacity) emit_entity_batch(batch);
}

void lp_pg_fi_entity_rows(Relation parent, const char *column, PresenceKey *keys, size_t count,
                          int16 *tiers, NativeKeyVisit visit, void *context)
{
    if (!tiers || !count) {
        lp_pg_indexed_keys(parent, column, keys, count, visit, context);
        return;
    }
    EntityBatch batch = {.tiers=tiers, .capacity=Min(count, (size_t)65536),
                         .visit=visit, .context=context};
    batch.hits = palloc(batch.capacity * sizeof(*batch.hits));
    batch.rows = palloc(batch.capacity * sizeof(*batch.rows));
    batch.slot = MakeSingleTupleTableSlot(RelationGetDescr(parent), &TTSOpsMinimalTuple);
    lp_pg_indexed_keys(parent, column, keys, count, collect_entity_hit, &batch);
    emit_entity_batch(&batch);
    ExecDropSingleTupleTableSlot(batch.slot);
    pfree(batch.hits);
    pfree(batch.rows);
}

static void entity_present_tier_visit(TupleTableSlot *slot, const PresenceKey *key, void *context)
{
    int16 *tiers = context; (void)slot;
    if (tiers[key->ordinal - 1] < 0) tiers[key->ordinal - 1] = 0;
}

void lp_pg_lookup_entity_tiers(const lp_id *ids, size_t count, int16 *tiers)
{
    if (!count) return;
    for (size_t i = 0; i < count; i++) tiers[i] = -1;
    if (count > MaxAllocHugeSize / sizeof(PresenceKey))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("Native entity tier lookup exceeds addressable memory")));
    Oid ent_target = lp_pg_relation("entity");
    bool has_ent_tier = (get_attnum(ent_target, "tier") != InvalidAttrNumber);
    Oid target = has_ent_tier ? ent_target : lp_pg_relation("physicality");
    const char *selected_e[] = {"id", "tier"};
    const char *selected_p[] = {"entity", "tier"};
    const char *column;
    Relation parent = lp_pg_read_parent(target, &column, has_ent_tier ? selected_e : selected_p, 2);
    PresenceKey *keys = palloc_extended(count * sizeof(*keys), MCXT_ALLOC_HUGE);
    for (size_t i = 0; i < count; i++) keys[i] = (PresenceKey){.id = ids[i], .ordinal = (int64)i + 1};
    lp_pg_fi_match_tiers(parent, column, keys, count, -1, -1, tiers, NULL);
    pfree(keys); table_close(parent, NoLock);
    if (!has_ent_tier) {
        size_t nmiss = 0;
        for (size_t i = 0; i < count; i++) {
            if (tiers[i] < 0) nmiss++;
        }
        if (nmiss > 0) {
            const char *sel_id[] = {"id"};
            const char *ecol;
            Relation ep = lp_pg_read_parent(ent_target, &ecol, sel_id, 1);
            PresenceKey *ekeys = palloc_extended(nmiss * sizeof(*ekeys), MCXT_ALLOC_HUGE);
            size_t m = 0;
            for (size_t i = 0; i < count; i++)
                if (tiers[i] < 0) ekeys[m++] = (PresenceKey){.id = ids[i], .ordinal = (int64)i + 1};
            lp_pg_fi_indexed_keys_until(ep, ecol, ekeys, m, entity_present_tier_visit, tiers, NULL, true);
            pfree(ekeys); table_close(ep, NoLock);
        }
    }
}

typedef struct { AttrNumber a_tier, a_mask, a_hilbert; lp_idmap *out_map; int16 *tiers; } EntityMetaCtx;
static void entity_meta_visit(TupleTableSlot *slot, const PresenceKey *key, void *context)
{
    EntityMetaCtx *c = context;
    bool nt = true, nm = true;
    int16 tier = c->tiers ? c->tiers[key->ordinal - 1] : 0;
    if (c->a_tier != InvalidAttrNumber) {
        Datum dt = slot_getattr(slot, c->a_tier, &nt);
        if (!nt) tier = DatumGetInt16(dt);
    }
    Datum dm = slot_getattr(slot, c->a_mask, &nm);
    PgEntityMeta *m = lp_idmap_get(c->out_map, &key->id, NULL);
    m->tier = tier;
    m->mask = nm ? 0 : DatumGetInt64(dm);
    if (c->a_hilbert != InvalidAttrNumber) {
        bool missing;
        Datum value=slot_getattr(slot,c->a_hilbert,&missing);
        if (missing) elog(ERROR,"Missing entity Hilbert key");
        m->hilbert=DatumGetInt64(value);
    }
    m->present = (c->a_tier != InvalidAttrNumber) ? !nt : !nm;
}

void lp_pg_lookup_entity_form(const lp_id *ids, size_t count, lp_idmap *out_map, bool need_tier, bool need_hilbert)
{
    if (!count || !out_map) return;
    if (count > MaxAllocHugeSize / sizeof(PresenceKey))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("Native entity meta lookup exceeds addressable memory")));
    Oid target = lp_pg_relation("entity");
    AttrNumber a_tier = need_tier ? get_attnum(target, "tier") : InvalidAttrNumber;
    const char *selected_t[] = { "id", "tier", "mask", "hilbert" };
    const char *selected_nt[] = { "id", "mask", "hilbert" };
    const char *column = NULL;
    Relation parent = lp_pg_read_parent(target, &column,
        a_tier != InvalidAttrNumber ? selected_t : selected_nt,
        (a_tier != InvalidAttrNumber ? 3 : 2) + need_hilbert);
    PresenceKey *keys = palloc_extended(count * sizeof(*keys), MCXT_ALLOC_HUGE);
    for (size_t i = 0; i < count; i++) keys[i] = (PresenceKey){ .id = ids[i], .ordinal = (int64)i + 1 };
    int16 *tiers = need_tier && a_tier == InvalidAttrNumber ? palloc_extended(count * sizeof(int16), MCXT_ALLOC_HUGE) : NULL;
    EntityMetaCtx ctx = { a_tier, get_attnum(target, "mask"),
        need_hilbert ? get_attnum(target, "hilbert") : InvalidAttrNumber, out_map, tiers };
    lp_pg_fi_entity_rows(parent, column, keys, count, tiers, entity_meta_visit, &ctx);
    if (tiers) pfree(tiers);
    pfree(keys);
    table_close(parent, NoLock);
}

void lp_pg_lookup_entity_meta(const lp_id *ids, size_t count, lp_idmap *out_map)
{
    lp_pg_lookup_entity_form(ids, count, out_map, true, false);
}

void lp_pg_lookup_entity_masks(const lp_id *ids, size_t count, lp_idmap *out_map)
{
    lp_pg_lookup_entity_form(ids, count, out_map, false, false);
}

typedef struct { AttrNumber a_rating, a_dev, a_vol, a_matches; lp_idmap *out_map; } StandingMapCtx;
static void standing_map_visit(TupleTableSlot *slot, const PresenceKey *key, void *context)
{
    StandingMapCtx *c = context;
    bool nr = true, nd = true, nv = true, nm = true;
    Datum dr = slot_getattr(slot, c->a_rating, &nr);
    Datum dd = slot_getattr(slot, c->a_dev, &nd);
    Datum dv = slot_getattr(slot, c->a_vol, &nv);
    Datum dm = slot_getattr(slot, c->a_matches, &nm);
    if (nr || nd || nv || nm) return;
    PgStandingEntry *e = lp_idmap_get(c->out_map, &key->id, NULL);
    e->rating = DatumGetFloat8(dr);
    e->deviation = DatumGetFloat8(dd);
    e->volatility = DatumGetFloat8(dv);
    e->matches = DatumGetInt64(dm);
    e->present = true;
}

void lp_pg_lookup_standings(const lp_id *ids, size_t count, lp_idmap *out_map)
{
    if (!count || !out_map) return;
    if (count > MaxAllocHugeSize / sizeof(PresenceKey))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("Native standing lookup exceeds addressable memory")));
    Oid target = lp_pg_relation("consensus");
    const char *selected[] = { "claim", "rating", "deviation", "volatility", "matches" };
    const char *column = NULL;
    Relation parent = lp_pg_read_parent(target, &column, selected, 5);
    PresenceKey *keys = palloc_extended(count * sizeof(*keys), MCXT_ALLOC_HUGE);
    for (size_t i = 0; i < count; i++) keys[i] = (PresenceKey){ .id = ids[i], .ordinal = (int64)i + 1 };
    StandingMapCtx ctx = {
        get_attnum(target, "rating"), get_attnum(target, "deviation"),
        get_attnum(target, "volatility"), get_attnum(target, "matches"),
        out_map
    };
    lp_pg_standing_keys(parent, column, keys, count, standing_map_visit, &ctx);
    pfree(keys);
    table_close(parent, NoLock);
}

static void sql_entity_coord_emit(int64 ordinal, const lp_id *id, int16 tier, Datum coord, int64 hilbert, void *context)
{
    PresenceOutput *out = context;
    ScopedGeo g = geo_of(coord);
    const double *p = xyzm(&g);
    Datum v[8] = {
        Int64GetDatum(ordinal + 1), id_datum(id), Int16GetDatum(tier),
        Float8GetDatum(p[0]), Float8GetDatum(p[1]), Float8GetDatum(p[2]), Float8GetDatum(p[3]),
        Int64GetDatum(hilbert)
    };
    bool n[8] = {false};
    set_put(out->fcinfo, out->output, out->descriptor, v, n);
    pfree(DatumGetPointer(v[1]));
}

PG_FUNCTION_INFO_V1(laplace_entity_coords);
Datum laplace_entity_coords(PG_FUNCTION_ARGS)
{
    PresenceOutput out = {.fcinfo = fcinfo};
    out.output = set_begin(fcinfo, "laplace_entity_coords", &out.descriptor);
    int count; lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &count);
    if (count > 0) lp_pg_lookup_entity_coords(ids, (size_t)count, sql_entity_coord_emit, &out);
    pfree(ids);
    return (Datum)0;
}

/* Form readers only need the point. Resolving tier here would copy every
 * matching tuple and visit physicality for each batch of entity hits. */
static void sql_entity_point_emit(int64 ordinal, const lp_id *id, int16 tier, Datum coord, int64 hilbert, void *context)
{
    PresenceOutput *out = context;
    ScopedGeo g = geo_of(coord);
    const double *p = xyzm(&g);
    Datum v[6] = {Int64GetDatum(ordinal + 1), id_datum(id),
                  Float8GetDatum(p[0]), Float8GetDatum(p[1]), Float8GetDatum(p[2]), Float8GetDatum(p[3])};
    bool n[6] = {false};
    (void)tier;
    (void)hilbert;
    set_put(out->fcinfo, out->output, out->descriptor, v, n);
    pfree(DatumGetPointer(v[1]));
}

PG_FUNCTION_INFO_V1(laplace_entity_points);
Datum laplace_entity_points(PG_FUNCTION_ARGS)
{
    PresenceOutput out = {.fcinfo = fcinfo};
    out.output = set_begin(fcinfo, "laplace_entity_points", &out.descriptor);
    int count;
    lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &count);
    if (count > 0) lp_pg_lookup_entity_coords_ex(ids, (size_t)count, false, sql_entity_point_emit, &out);
    pfree(ids);
    return (Datum)0;
}

void lp_pg_read_attestation_pk(const lp_id *claims, int n, const lp_idmap *roots, PgAttrRows *out, lp_idmap *witnesses)
{
    lp_pg_read_attestation_pk_present(claims, n, roots, out, witnesses, NULL);
}

typedef struct {
    const lp_idmap *roots;
    lp_idmap *published, *seen_wits;
    PgAttrRows *out;
    AttrNumber ac, aw, al, ag, atk, asc, ap, at;
} AttestationScan;

/* The unique claim/witness/lineage index orders null lineages last.
 * Bitmap heap order must never become floating point reduction order. */
static int attestation_key_order(const void *a, const void *b)
{
    const PgAttrRow *x = a, *y = b;
    int cmp = lp_id_cmp(&x->claim, &y->claim);
    if (!cmp) cmp = lp_id_cmp(&x->trunk, &y->trunk);
    if (!cmp) cmp = (int)y->has_dependence - (int)x->has_dependence;
    if (!cmp && x->has_dependence) cmp = lp_id_cmp(&x->dependence, &y->dependence);
    return cmp;
}

static void read_attestation_row(TupleTableSlot *slot, const PresenceKey *key, void *context)
{
    AttestationScan *scan = context;
    (void)key;
    CHECK_FOR_INTERRUPTS();
    bool missing; Datum val;
    PgAttrRow row = {.witness = 1};
    val = slot_getattr(slot, scan->ac, &missing);
    if (missing) ereport(ERROR, (errmsg("laplace attestation: null claim")));
    memcpy(row.claim.b, DatumGetPointer(val), 16);
    val = slot_getattr(slot, scan->aw, &missing);
    if (missing) ereport(ERROR, (errmsg("laplace attestation: null witness")));
    memcpy(row.trunk.b, DatumGetPointer(val), 16);
    if (lp_id_eq(&row.claim, &row.trunk)) { return; }
    /* The claim is published even if the caller excludes this witness.
     * Do not fetch excluded testimony or hydrate its registry. */
    if (scan->published) lp_idmap_put(scan->published, &row.claim, NULL);
    if (scan->roots && lp_idmap_find(scan->roots, &row.trunk) < 0) { return; }
    val = slot_getattr(slot, scan->al, &missing);
    row.has_dependence = !missing;
    if (!missing) memcpy(row.dependence.b, DatumGetPointer(val), 16);
    val = slot_getattr(slot, scan->ag, &missing);
    int64 games = missing ? 0 : DatumGetInt64(val);
    val = slot_getattr(slot, scan->atk, &missing);
    int64 tokens = missing ? games : DatumGetInt64(val);
    val = slot_getattr(slot, scan->asc, &missing);
    double mean_score = missing ? 0.0 : DatumGetFloat8(val);
    val = slot_getattr(slot, scan->ap, &missing);
    row.position = missing ? 0 : (uint32_t)DatumGetInt32(val);
    val = slot_getattr(slot, scan->at, &missing);
    row.trust = missing ? 0.0 : DatumGetFloat8(val);
    row.source_trust = row.trust;
    row.games = (double)games;
    row.tokens = (double)(tokens >= games ? tokens : games);
    row.score = (double)games * mean_score;
    lp_idmap_put(scan->seen_wits, &row.trunk, NULL);
    row.trust_missing = missing;
    lp_push(scan->out, row);
}

static PresenceKey *attestation_keys(const lp_id *claims, int n, Oid *type)
{
    Oid target = lp_pg_relation("attestation");
    const char *selected[] = {"claim", "witness", "lineage", "games", "tokens", "score", "position", "trust"};
    const char *column;
    Relation parent = lp_pg_read_parent(target, &column, selected, 8);
    *type = get_atttype(target, get_attnum(target, "claim"));
    PartitionKey pkey = RelationGetPartitionKey(parent);
    PartitionDesc pdesc = pkey ? RelationGetPartitionDesc(parent, true) : NULL;
    PresenceKey *keys = palloc_extended((Size)n * sizeof(*keys), MCXT_ALLOC_HUGE);
    for (int i = 0; i < n; i++)
        keys[i] = (PresenceKey){
            .partition = lp_pg_enrichment_partition(target, pkey, pdesc, PointerGetDatum(&claims[i])),
            .id = claims[i], .ordinal = i
        };
    table_close(parent, NoLock);

    lp_sort(keys, (size_t)n, sizeof(*keys), lp_pg_fi_presence_order);
    return keys;
}

/* A scope proof needs just the two leading keys of the canonical unique
 * index. Registration rows are self-pairs. For a source without a registration
 * the row must supply its own trust, as in read_attestation_row. */
static void read_witness_keys(const lp_id *claims, int n, const lp_idmap *roots,
                              const lp_idmap *registered, bool *allowed,
                              lp_idmap *counts, PgWitnessLinks *links, int64 *lineages)
{
    if (!n) return;
    Oid type;
    PresenceKey *keys = attestation_keys(claims, n, &type);
    const Oid *parts, *pks;
    int nparts = lp_pg_canonical_partitions("attestation", &parts, &pks, NULL, NULL);
    Snapshot snapshot = GetActiveSnapshot();
    int64 covered = 0, fetched = 0;
    PgWitnessLink last={0};
    bool have_last=false;
    for (size_t first = 0; first < (size_t)n;) {
        size_t end = first + 1;
        while (end < (size_t)n && keys[end].partition == keys[first].partition) end++;
        Oid oid = keys[first].partition, pk = InvalidOid;
        for (int p = 0; p < nparts; p++) if (parts[p] == oid) { pk = pks[p]; break; }
        if (!OidIsValid(pk)) ereport(ERROR, (errmsg("missing attestation proof index")));
        Relation table = table_open(oid, AccessShareLock);
        Relation index = index_open(pk, AccessShareLock);
        if (index->rd_rel->relam != BTREE_AM_OID || index->rd_index->indnkeyatts < 2 ||
            index->rd_index->indkey.values[0] != get_attnum(oid, "claim") ||
            index->rd_index->indkey.values[1] != get_attnum(oid, "witness") ||
            !index_can_return(index, 1) || !index_can_return(index, 2))
            ereport(ERROR, (errmsg("expected covering attestation claim and witness keys")));
        AttrNumber trust = get_attnum(oid, "trust");
        Oid eq = get_opfamily_member(index->rd_opfamily[0],type,type,BTEqualStrategyNumber);
        TupleTableSlot *slot = table_slot_create(table, NULL);
        PgVisibilityPins vm = lp_pg_vm_pins(table,end-first>1);
        IndexScanDesc scan = index_beginscan(table, index, snapshot, NULL, 1, 0);
        scan->xs_want_itup = true;
        for (size_t base = first; base < end;) {
            size_t limit = Min(end, base + lp_pg_fi_array_ids());
            lp_pg_fi_read_ahead(index, keys + base, NULL, limit - base);
            Datum *values = palloc_array(Datum,limit-base);
            for (size_t i=base; i<limit; i++) values[i-base]=PointerGetDatum(&keys[i].id);
            ArrayType *ids = construct_array(values,(int)(limit-base),type,sizeof(lp_id),false,TYPALIGN_CHAR);
            pfree(values);
            ScanKeyData key;
            ScanKeyEntryInitialize(&key,SK_SEARCHARRAY,1,BTEqualStrategyNumber,type,
                                   index->rd_indcollation[0],get_opcode(eq),PointerGetDatum(ids));
            index_rescan(scan,&key,1,NULL,0);
            ItemPointer tid;
            size_t at = base;
            while ((tid = index_getnext_tid(scan,ForwardScanDirection)) != NULL) {
                CHECK_FOR_INTERRUPTS();
                bool nc, nw;
                Datum c = index_getattr(scan->xs_itup,1,scan->xs_itupdesc,&nc);
                Datum w = index_getattr(scan->xs_itup,2,scan->xs_itupdesc,&nw);
                if (nc || nw || scan->xs_recheck)
                    ereport(ERROR,(errmsg("invalid attestation proof keys")));
                const lp_id *claim = (const lp_id *)DatumGetPointer(c);
                const lp_id *witness = (const lp_id *)DatumGetPointer(w);
                if (lp_id_eq(claim,witness) || (roots && lp_idmap_find(roots,witness)<0)) continue;
                while (at < limit && lp_id_cmp(&keys[at].id,claim)<0) at++;
                if (at == limit || !lp_id_eq(&keys[at].id,claim))
                    ereport(ERROR,(errmsg("unexpected claim in attestation proof")));
                bool needs_trust = lp_idmap_find(registered,witness)<0;
                BlockNumber block = ItemPointerGetBlockNumber(tid);
                if (!needs_trust && lp_pg_vm_visible(table,block,&vm)) {
                    PredicateLockPage(table,block,snapshot);
                    covered++;
                } else {
                    fetched++;
                    if (!index_fetch_heap(scan,slot)) continue;
                    if (needs_trust && slot_attisnull(slot,trust))
                        ereport(ERROR,(errcode(ERRCODE_DATA_EXCEPTION),
                                       errmsg("laplace attestation: unregistered witness for NULL-trust row")));
                    ExecClearTuple(slot);
                }
                if (allowed) allowed[keys[at].ordinal] = true;
                /* Each visible lineage is a testimony row. The witness
                 * count below deliberately collapses those same rows. */
                if (lineages) ++lineages[keys[at].ordinal];
                if (counts) {
                    /* Scan keys are unique and the ordered B-tree returns
                     * all lineages for one pair consecutively. Only a
                     * visible version can suppress the next occurrence. */
                    if (have_last && lp_id_eq(&last.claim,claim) && lp_id_eq(&last.trunk,witness)) continue;
                    last=(PgWitnessLink){*claim,*witness};
                    have_last=true;
                    int64 *count=lp_idmap_lookup(counts,claim);
                    if (!count) elog(ERROR,"missing claim in witness count");
                    ++*count;
                    if (links) lp_push(links,last);
                }
            }
            pfree(ids);
            base = limit;
        }
        lp_pg_vm_end(&vm);
        index_endscan(scan);
        ExecDropSingleTupleTableSlot(slot);
        index_close(index, NoLock);
        table_close(table, NoLock);
        first = end;
    }
    elog(DEBUG1,"Laplace proof keys: %d candidates, " INT64_FORMAT " covered, " INT64_FORMAT " heap checks",
         n,covered,fetched);
    pfree(keys);
}

void lp_pg_attestation_proofs(const lp_id *claims, int n, const lp_idmap *roots,
                              const lp_idmap *registered, bool *allowed)
{
    read_witness_keys(claims,n,roots,registered,allowed,NULL,NULL,NULL);
}

static int witness_link_order(const void *a,const void *b)
{
    const PgWitnessLink *x=a,*y=b;
    int c=lp_id_cmp(&x->claim,&y->claim);
    return c ? c : lp_id_cmp(&x->trunk,&y->trunk);
}

static void claim_counts(const lp_idmap *claims, lp_idmap *counts, PgWitnessLinks *links, int64 *lineages)
{
    size_t n=lp_idmap_count(claims);
    if (!n) return;
    if (n>INT_MAX) ereport(ERROR,(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                                 errmsg("too many claims for witness counts")));
    if (counts) for (size_t i=0;i<n;i++) {
        CHECK_FOR_INTERRUPTS();
        *(int64 *)lp_idmap_get(counts,lp_idmap_key(claims,i),NULL)=0;
    }
    lp_idmap *registered=lp_idmap_sized(sizeof(PgSeriesWitness));
    PG_TRY(); {
        lp_pg_scan_all_witnesses(lp_pg_witness_metadata,registered);
        read_witness_keys(lp_idmap_keys(claims),(int)n,NULL,registered,NULL,counts,links,lineages);
        if (links && links->n>1) lp_sort(links->v,links->n,sizeof(PgWitnessLink),witness_link_order);
    } PG_FINALLY(); {
        lp_idmap_free(registered);
    } PG_END_TRY();
}

void lp_pg_claim_witness_counts(const lp_idmap *claims, lp_idmap *counts, PgWitnessLinks *links)
{
    claim_counts(claims,counts,links,NULL);
}

void lp_pg_claim_lineage_counts(const lp_idmap *claims, int64 *lineages)
{
    claim_counts(claims,NULL,NULL,lineages);
}

void lp_pg_read_attestation_pk_present(const lp_id *claims, int n, const lp_idmap *roots, PgAttrRows *out, lp_idmap *witnesses, lp_idmap *published)
{
    if (n <= 0) return;
    Oid native_id;
    PresenceKey *keys = attestation_keys(claims, n, &native_id);
    size_t nuniq = 0;
    for (size_t i = 0; i < (size_t)n; i++)
        if (nuniq == 0 || !lp_id_eq(&keys[nuniq - 1].id, &keys[i].id))
            keys[nuniq++] = keys[i];

    const Oid *parts = NULL, *pks = NULL;
    int nparts = lp_pg_canonical_partitions("attestation", &parts, &pks, NULL, NULL);
    Snapshot snap = GetActiveSnapshot();
    /* A presence request must also see excluded witnesses. Otherwise
     * intersect both PK columns before fetching testimony from the heap. */
    size_t nw = roots && !published ? lp_idmap_count(roots) : 0;
    ArrayType *scope = nw && nw <= frontier_window_ids()
        ? id_array_of(native_id,lp_idmap_keys(roots),(int)nw) : NULL;
    size_t start_n = out->n;
    lp_idmap *seen_wits = lp_idmap_new();

    PG_TRY(); {
        for (size_t begin = 0; begin < nuniq;) {
            CHECK_FOR_INTERRUPTS();
            size_t end = begin + 1;
            while (end < nuniq && keys[end].partition == keys[begin].partition) end++;
            Oid partOid = keys[begin].partition;
            Relation part = table_open(partOid, AccessShareLock);
            Oid pkOid = InvalidOid;
            for (int p = 0; p < nparts; p++) if (parts[p] == partOid) { pkOid = pks[p]; break; }
            if (!OidIsValid(pkOid)) pkOid = RelationGetPrimaryKeyIndex(part, false);
            if (!OidIsValid(pkOid)) ereport(ERROR, (errmsg("Native attestation reader: partition has no primary index")));
            Relation idx = index_open(pkOid, AccessShareLock);

            AttestationScan reader = {
                .roots = roots, .published = published, .seen_wits = seen_wits, .out = out,
                .ac = get_attnum(partOid, "claim"), .aw = get_attnum(partOid, "witness"),
                .al = get_attnum(partOid, "lineage"), .ag = get_attnum(partOid, "games"),
                .atk = get_attnum(partOid, "tokens"), .asc = get_attnum(partOid, "score"),
                .ap = get_attnum(partOid, "position"), .at = get_attnum(partOid, "trust")
            };
            TupleTableSlot *slot = table_slot_create(part, NULL);
            ScanKeyData witness;
            bool scoped = scope && idx->rd_index->indnkeyatts >= 2 &&
                          idx->rd_index->indkey.values[1] == reader.aw;
            if (scoped) {
                Oid eq = get_opfamily_member(idx->rd_opfamily[1],native_id,native_id,BTEqualStrategyNumber);
                ScanKeyEntryInitialize(&witness,SK_SEARCHARRAY,2,BTEqualStrategyNumber,native_id,
                                       idx->rd_indcollation[1],get_opcode(eq),PointerGetDatum(scope));
            }
            if (end - begin > 1 || scoped) {
                size_t before = out->n;
                lp_pg_fi_batch_bitmap(part, idx, snap, native_id, reader.ac, keys + begin,
                                      end - begin, NULL, NULL, NULL, slot, read_attestation_row, &reader, NULL,
                                      scoped ? &witness : NULL);
                if (out->n - before > 1)
                    lp_sort(out->v + before, out->n - before, sizeof(PgAttrRow), attestation_key_order);
            } else {
                Oid eq_op = get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
                ScanKeyData sk;
                ScanKeyEntryInitialize(&sk, 0, 1, BTEqualStrategyNumber, native_id, idx->rd_indcollation[0],
                                       get_opcode(eq_op), PointerGetDatum(&keys[begin].id));
                IndexScanDesc scan = index_beginscan(part, idx, snap, NULL, 1, 0);
                index_rescan(scan, &sk, 1, NULL, 0);
                while (index_getnext_slot(scan, ForwardScanDirection, slot)) {
                    read_attestation_row(slot, keys + begin, &reader);
                    ExecClearTuple(slot);
                }
                index_endscan(scan);
            }
            ExecDropSingleTupleTableSlot(slot);
            index_close(idx, NoLock); table_close(part, NoLock);
            begin = end;
        }

        if (scope) pfree(scope);
        if (lp_idmap_count(seen_wits) > 0) {
            lp_idmap *reg = lp_idmap_sized(sizeof(PgSeriesWitness));
            PG_TRY(); {
                lp_pg_lookup_witnesses(lp_idmap_keys(seen_wits), lp_idmap_count(seen_wits), true, lp_pg_witness_metadata, reg);
                for (size_t k = start_n; k < out->n; k++) {
                    PgAttrRow *r = &out->v[k];
                    const PgSeriesWitness *rw = lp_idmap_lookup(reg, &r->trunk);
                    bool tn = r->trust_missing;
                    if (rw) {
                        r->source_trust = rw->trust;
                        if (tn) r->trust = rw->trust;
                    } else if (tn) {
                        ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION), errmsg("laplace attestation: unregistered witness for NULL-trust row")));
                    }
                    if (witnesses) {
                        bool fresh = false;
                        PgSeriesWitness *w = lp_idmap_get(witnesses, &r->trunk, &fresh);
                        if (rw) {
                            if (fresh) *w = *rw;
                        } else if (fresh || !r->has_dependence) {
                            w->trust = r->trust;
                            w->has_lineage = r->has_dependence;
                            if (r->has_dependence) w->lineage = r->dependence;
                        }
                    }
                }
            } PG_FINALLY(); {
                lp_idmap_free(reg);
            } PG_END_TRY();
        }
    } PG_FINALLY(); {
        lp_idmap_free(seen_wits);
        pfree(keys);
    } PG_END_TRY();
}
