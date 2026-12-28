/* Partition-routed B-tree primary index kernel, canonical partition directory,
 * stored row readers (laplace_entities, laplace_physicalities, laplace_standings,
 * laplace_standings_scoped), and path frontier lookup (lp_pg_lookup_paths). */
#include "frontier_index_internal.h"
#include "nodes/tidbitmap.h"

/* Consensus and attestation readers restore canonical order. Collect
 * matching PK locations before fetching tuples so that PG18 can schedule
 * heap reads in block order. Recheck every ID (including lossy pages) and
 * scatter all duplicate ordinals. The snapshot and array are the same as
 * for the ordered index path. */
void lp_pg_fi_claim_bitmap(Relation table,Relation index,Snapshot snap,ScanKey key,
                            AttrNumber attr,PresenceKey *keys,size_t begin,size_t end,
                            TupleConversionMap *conversion,TupleTableSlot *projected,
                            TupleTableSlot *slot,NativeKeyVisit visit,void *context)
{
    TIDBitmap *pages=tbm_create((size_t)work_mem*1024,NULL);
    IndexScanDesc scan=index_beginscan_bitmap(index,snap,NULL,1);
    index_rescan(scan,key,1,NULL,0);
    index_getbitmap(scan,pages);
    index_endscan(scan);
    if(!tbm_is_empty(pages)){
        TableScanDesc heap=table_beginscan_bm(table,snap,0,NULL);
        heap->st.rs_tbmiterator=tbm_begin_iterate(pages,NULL,InvalidDsaPointer);
        bool recheck;
        uint64 lossy=0,exact=0;
        while(table_scan_bitmap_next_tuple(heap,slot,&recheck,&lossy,&exact)){
            CHECK_FOR_INTERRUPTS();
            bool missing;
            Datum found=slot_getattr(slot,attr,&missing);
            if(missing)ereport(ERROR,(errmsg("Native bitmap reader: null claim ID")));
            const lp_id *id=(const lp_id *)DatumGetPointer(found);
            size_t lo=begin,hi=end;
            while(lo<hi){
                size_t mid=lo+(hi-lo)/2;
                if(memcmp(keys[mid].id.b,id->b,sizeof(lp_id))<0)lo=mid+1;
                else hi=mid;
            }
            if(lo<end && lp_id_eq(&keys[lo].id,id)){
                TupleTableSlot *row=conversion?execute_attr_map_slot(conversion->attrMap,slot,projected):slot;
                do{visit(row,keys+lo,context);lo++;}while(lo<end && lp_id_eq(&keys[lo].id,id));
                if(projected)ExecClearTuple(projected);
            }
            ExecClearTuple(slot);
        }
        tbm_end_iterate(&heap->st.rs_tbmiterator);
        table_endscan(heap);
        elog(DEBUG1,"Laplace %s bitmap keys=%zu exact_pages=" UINT64_FORMAT " lossy_pages=" UINT64_FORMAT,
             RelationGetRelationName(table),end-begin,exact,lossy);
    }
    tbm_free(pages);
}

typedef struct {
    const char *name;
    Oid parent;
    int nparts;
    bool by_tier;
    int16 min_tier[256];
    int16 max_tier[256];
    Oid parts[256];
    Oid pks[256];
    Oid aux[256];
    Oid aux2[256];
} CanonicalPartDir;

static CanonicalPartDir part_dirs[4] = {
    {.name = "entity"}, {.name = "physicality"}, {.name = "attestation"}, {.name = "consensus"}
};
static uint64 part_dir_gen;

Oid lp_pg_fi_find_unique_col_btree(Relation part, AttrNumber target_col)
{
    if (target_col == InvalidAttrNumber) return InvalidOid;
    List *idxs = RelationGetIndexList(part);
    ListCell *lc;
    Oid found = InvalidOid;
    foreach(lc, idxs) {
        Oid ioid = lfirst_oid(lc);
        Relation idx = index_open(ioid, AccessShareLock);
        if (idx->rd_rel->relam == BTREE_AM_OID && idx->rd_index &&
            idx->rd_index->indisvalid && idx->rd_index->indisready && idx->rd_index->indislive &&
            idx->rd_index->indisunique && idx->rd_index->indnkeyatts >= 1 &&
            idx->rd_index->indkey.values[0] == target_col) {
            found = ioid;
            bool is_pk = idx->rd_index->indisprimary;
            index_close(idx, NoLock);
            if (is_pk) break;
            continue;
        }
        index_close(idx, NoLock);
    }
    list_free(idxs);
    return found;
}

static void refresh_part_dir(CanonicalPartDir *dir)
{
    Oid target = lp_pg_relation(dir->name);
    if (dir->parent == target && dir->nparts > 0) return;
    memset(dir->parts, 0, sizeof(dir->parts));
    memset(dir->pks, 0, sizeof(dir->pks));
    memset(dir->aux, 0, sizeof(dir->aux));
    memset(dir->aux2, 0, sizeof(dir->aux2));
    Relation parent = table_open(target, AccessShareLock);
    PartitionKey pk = RelationGetPartitionKey(parent);
    PartitionDesc pd = parent->rd_rel->relkind == RELKIND_PARTITIONED_TABLE ? RelationGetPartitionDesc(parent, true) : NULL;
    int n = pd ? pd->nparts : 1;
    if (n > 256) ereport(ERROR, (errmsg("Native partition directory: %s has %d partitions (> 256)", dir->name, n)));
    bool is_entity = strcmp(dir->name, "entity") == 0;
    bool is_physicality = strcmp(dir->name, "physicality") == 0;
    bool is_attestation = strcmp(dir->name, "attestation") == 0;
    AttrNumber a_tier = get_attnum(target, "tier");
    AttrNumber unique_col = is_entity ? get_attnum(target, "id") : is_physicality ? get_attnum(target, "entity") : InvalidAttrNumber;
    dir->by_tier = (pk && pd && pk->strategy == PARTITION_STRATEGY_RANGE && pk->partnatts == 1 &&
                    a_tier != InvalidAttrNumber && pk->partattrs[0] == a_tier);
    for (int i = 0; i < n; i++) {
        dir->min_tier[i] = PG_INT16_MIN;
        dir->max_tier[i] = PG_INT16_MAX;
    }
    if (dir->by_tier && pd->boundinfo && pd->boundinfo->ndatums >= 2) {
        PartitionBoundInfo bi = pd->boundinfo;
        for (int b = 0; b + 1 < bi->ndatums; b++) {
            int pi = bi->indexes[b + 1];
            if (pi < 0 || pi >= n) continue;
            int16 lo = (bi->kind[b][0] == PARTITION_RANGE_DATUM_MINVALUE)
                ? PG_INT16_MIN : DatumGetInt16(bi->datums[b][0]);
            int16 hi = (bi->kind[b + 1][0] == PARTITION_RANGE_DATUM_MAXVALUE)
                ? PG_INT16_MAX : (int16)(DatumGetInt16(bi->datums[b + 1][0]) - 1);
            dir->min_tier[pi] = lo;
            dir->max_tier[pi] = hi;
        }
    }
    for (int i = 0; i < n; i++) {
        Oid poid = pd ? pd->oids[i] : target;
        dir->parts[i] = poid;
        Relation part = table_open(poid, AccessShareLock);
        if (is_entity || is_physicality) {
            AttrNumber part_col = get_attnum(poid, is_entity ? "id" : "entity");
            Oid uoid = lp_pg_fi_find_unique_col_btree(part, part_col);
            dir->pks[i] = OidIsValid(uoid) ? uoid : RelationGetPrimaryKeyIndex(part, false);
        } else {
            dir->pks[i] = RelationGetPrimaryKeyIndex(part, false);
        }
        (void)unique_col;
        if (is_entity || is_attestation) {
            List *idxs = RelationGetIndexList(part);
            ListCell *lc;
            AttrNumber pc = is_attestation ? get_attnum(poid, "claim") : InvalidAttrNumber;
            AttrNumber pw = is_attestation ? get_attnum(poid, "witness") : InvalidAttrNumber;
            AttrNumber pl = is_attestation ? get_attnum(poid, "lineage") : InvalidAttrNumber;
            foreach(lc, idxs) {
                Oid ioid = lfirst_oid(lc);
                Relation idx = index_open(ioid, AccessShareLock);
                if (idx->rd_index && idx->rd_index->indisvalid && idx->rd_index->indisready && idx->rd_index->indislive) {
                    if (is_entity && idx->rd_rel->relam == GIST_AM_OID && idx->rd_index->indnkeyatts >= 1) {
                        char *opfname = get_opfamily_name(idx->rd_opfamily[0], true);
                        if (opfname && strcmp(opfname, "laplace_point4d_ops") == 0 && !OidIsValid(dir->aux[i]))
                            dir->aux[i] = ioid;
                        else if (opfname && strcmp(opfname, "laplace_angular4d_ops") == 0 && !OidIsValid(dir->aux2[i]))
                            dir->aux2[i] = ioid;
                        if (opfname) pfree(opfname);
                    } else if (is_attestation && idx->rd_rel->relam == BTREE_AM_OID) {
                        List *pred = RelationGetIndexPredicate(idx);
                        if (!OidIsValid(dir->pks[i]) && idx->rd_index->indisunique &&
                            pred == NIL &&
                            idx->rd_index->indnkeyatts >= 3 && pc != InvalidAttrNumber &&
                            pw != InvalidAttrNumber && pl != InvalidAttrNumber &&
                            idx->rd_index->indkey.values[0] == pc &&
                            idx->rd_index->indkey.values[1] == pw &&
                            idx->rd_index->indkey.values[2] == pl)
                            dir->pks[i] = ioid;
                        else if (!OidIsValid(dir->aux[i]) && idx->rd_index->indisunique &&
                                 pred != NIL &&
                                 idx->rd_index->indnkeyatts == 1 && pc != InvalidAttrNumber &&
                                 idx->rd_index->indkey.values[0] == pc)
                            dir->aux[i] = ioid;
                    }
                }
                index_close(idx, NoLock);
            }
            list_free(idxs);
        }
        table_close(part, NoLock);
    }
    table_close(parent, NoLock);
    dir->parent = target;
    dir->nparts = n;
}

int lp_pg_canonical_partitions(const char *relname, const Oid **parts, const Oid **pks, const Oid **aux, const Oid **aux2)
{
    uint64 gen = lp_pg_binding_generation();
    if (part_dir_gen != gen) {
        for (size_t i = 0; i < lengthof(part_dirs); i++) { part_dirs[i].parent = InvalidOid; part_dirs[i].nparts = 0; }
        part_dir_gen = gen;
    }
    CanonicalPartDir *dir = NULL;
    for (size_t i = 0; i < lengthof(part_dirs); i++) if (strcmp(part_dirs[i].name, relname) == 0) { dir = &part_dirs[i]; break; }
    if (!dir) ereport(ERROR, (errmsg("Native partition directory: unknown canonical relation %s", relname)));
    refresh_part_dir(dir);
    if (parts) *parts = dir->parts;
    if (pks) *pks = dir->pks;
    if (aux) *aux = dir->aux;
    if (aux2) *aux2 = dir->aux2;
    return dir->nparts;
}

int lp_pg_canonical_tier_bounds(const char *relname, const int16 **min_tiers, const int16 **max_tiers)
{
    (void)lp_pg_canonical_partitions(relname, NULL, NULL, NULL, NULL);
    CanonicalPartDir *dir = NULL;
    for (size_t i = 0; i < lengthof(part_dirs); i++) if (strcmp(part_dirs[i].name, relname) == 0) { dir = &part_dirs[i]; break; }
    if (min_tiers) *min_tiers = dir->min_tier;
    if (max_tiers) *max_tiers = dir->max_tier;
    return dir->nparts;
}

int lp_pg_fi_presence_order(const void *a, const void *b)
{
    const PresenceKey *x = a, *y = b;
    /* ID order groups nonoverlapping ranges independently of relation OIDs. */
    int compare = memcmp(x->id.b, y->id.b, sizeof(lp_id));
    return compare ? compare : (x->ordinal > y->ordinal) - (x->ordinal < y->ordinal);
}

int lp_pg_fi_cmp_lp_id(const void *a, const void *b)
{
    return memcmp(((const lp_id *)a)->b, ((const lp_id *)b)->b, sizeof(lp_id));
}

Oid lp_pg_enrichment_partition(Oid target, PartitionKey key, PartitionDesc partitions, Datum value)
{
    if (partitions) {
        bool equal;
        int bound = partition_range_datum_bsearch(key->partsupfunc,
            key->partcollation, partitions->boundinfo, 1, &value, &equal);
        int index = partitions->boundinfo->indexes[bound + 1];
        if (index < 0) index = partitions->boundinfo->default_index;
        if (index >= 0) return partitions->oids[index];
    }
    return target;
}

static int tier_probe_priority(int16 lo, int16 hi, bool is_paths)
{
    if (lo <= 1 && hi >= 1) return is_paths ? 2 : 0;
    if (lo <= 3 && hi >= 3) return is_paths ? 0 : 1;
    if (lo <= 2 && hi >= 2) return is_paths ? 1 : 2;
    if (lo <= 4 && hi >= 4) return 3;
    if (lo <= 5 && hi >= 5) return 4;
    if (lo <= 6 && hi >= 6) return 5;
    if (lo <= 7 && hi >= 7) return 6;
    if (lo >= 8) return 7;
    return 8;
}

/* Shared indexed membership kernel for client frontiers and the final flat
 * overlap verification. Neither path reads coordinates to establish identity. */
static void indexed_keys_until(Relation parent, const char *column, PresenceKey *keys, size_t count,
                               NativeKeyVisit visit, void *context, const bool *done, bool presence_only,
                               bool unordered_standings, int16 min_tier, int16 max_tier,
                               int16 *tier_output)
{
    if (!count) return;
    Oid target = RelationGetRelid(parent);
    AttrNumber attribute = get_attnum(target, column);
    AttrNumber tier_att = get_attnum(target, "tier");
    PartitionKey key = RelationGetPartitionKey(parent);
    bool by_tier = (key && key->strategy == PARTITION_STRATEGY_RANGE && key->partnatts == 1 &&
                    tier_att != InvalidAttrNumber && key->partattrs[0] == tier_att);
    if ((key && !by_tier && (key->strategy != PARTITION_STRATEGY_RANGE || key->partnatts != 1
        || key->partattrs[0] != attribute)) || (!key && parent->rd_rel->relkind != RELKIND_RELATION))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("Native presence requires canonical ID range partitions")));
    Oid native_id = get_atttype(target, attribute);
    size_t array_ids = Min((MaxAllocSize - ARR_OVERHEAD_NONULLS(1)) / sizeof(lp_id), (size_t)65536u);

    if (by_tier) {
        lp_sort(keys, (size_t)count, sizeof(*keys), lp_pg_fi_presence_order);
        typedef struct { size_t begin, end; } UniqueSpan;
        UniqueSpan *spans = palloc_extended(count * sizeof(*spans), MCXT_ALLOC_HUGE);
        lp_id *rem_ids = palloc_extended(count * sizeof(lp_id), MCXT_ALLOC_HUGE);
        size_t *rem_u = palloc_extended(count * sizeof(size_t), MCXT_ALLOC_HUGE);
        bool *matched = palloc_extended(count * sizeof(bool), MCXT_ALLOC_HUGE | MCXT_ALLOC_ZERO);
        size_t nu = 0;
        for (size_t i = 0; i < count;) {
            size_t j = i + 1;
            while (j < count && lp_id_eq(&keys[j].id, &keys[i].id)) j++;
            spans[nu] = (UniqueSpan){i, j};
            rem_ids[nu] = keys[i].id;
            rem_u[nu] = nu;
            nu++;
            i = j;
        }

        PartitionDesc pd = RelationGetPartitionDesc(parent, true);
        const char *relname = RelationGetRelationName(parent);
        bool is_canon = (RelationGetNamespace(parent) == lp_pg_schema() &&
                         (strcmp(relname, "entity") == 0 || strcmp(relname, "physicality") == 0));
        bool is_paths = (strcmp(relname, "physicality") == 0);
        const Oid *parts = NULL, *pks = NULL;
        const int16 *min_t = NULL, *max_t = NULL;
        int nparts = 0, nsel = 0;
        Oid local_parts[256], local_pks[256];
        int order[256], prio[256];
        int16 eff_min = min_tier >= 0 ? min_tier : PG_INT16_MIN;
        int16 eff_max = max_tier >= 0 ? max_tier : PG_INT16_MAX;
        if (is_canon) {
            nparts = lp_pg_canonical_partitions(relname, &parts, &pks, NULL, NULL);
            (void)lp_pg_canonical_tier_bounds(relname, &min_t, &max_t);
            for (int p = 0; p < nparts; p++) {
                if ((min_tier >= 0 && max_t[p] < eff_min) || (max_tier >= 0 && min_t[p] > eff_max)) continue;
                order[nsel] = p;
                prio[nsel] = tier_probe_priority(min_t[p], max_t[p], is_paths);
                nsel++;
            }
            for (int a = 1; a < nsel; a++) { int k = order[a], pk = prio[a], b = a - 1; while (b >= 0 && prio[b] > pk) { order[b + 1] = order[b]; prio[b + 1] = prio[b]; b--; } order[b + 1] = k; prio[b + 1] = pk; }
        } else {
            nparts = pd ? pd->nparts : 0;
            if (nparts > 256) ereport(ERROR, (errmsg("Native tier presence: too many partitions (%d)", nparts)));
            for (int p = 0; p < nparts; p++) { local_parts[p] = pd->oids[p]; local_pks[p] = InvalidOid; order[p] = p; prio[p] = p; }
            parts = local_parts; pks = local_pks; nsel = nparts;
        }

        size_t remaining = nu;
        Snapshot snap = GetActiveSnapshot();
        PG_TRY(); {
            if (nu >= 512 && nsel > 1) {
                enum { NSAMP = 32 };
                Datum samp_vals[NSAMP];
                for (int s = 0; s < NSAMP; s++)
                    samp_vals[s] = PointerGetDatum(&rem_ids[((size_t)s * nu) / NSAMP]);
                ArrayType *samp_arr = construct_array(samp_vals, NSAMP, native_id, sizeof(lp_id), false, TYPALIGN_CHAR);
                for (int oi = 0; oi < nsel; oi++) {
                    int p = order[oi];
                    Relation stbl = table_open(parts[p], AccessShareLock);
                    if (RelationGetNumberOfBlocks(stbl) == 0) { table_close(stbl, NoLock); continue; }
                    Oid spk = pks[p];
                    if (!OidIsValid(spk)) spk = lp_pg_fi_find_unique_col_btree(stbl, get_attnum(parts[p], column));
                    if (!OidIsValid(spk)) spk = RelationGetPrimaryKeyIndex(stbl, false);
                    int hits = 0;
                    if (OidIsValid(spk)) {
                        Relation sidx = index_open(spk, AccessShareLock);
                        Oid seq = get_opfamily_member(sidx->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
                        ScanKeyData ssk;
                        ScanKeyEntryInitialize(&ssk, SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                            sidx->rd_indcollation[0], get_opcode(seq), PointerGetDatum(samp_arr));
                        IndexScanDesc sscan = index_beginscan(stbl, sidx, snap, NULL, 1, 0);
                        index_rescan(sscan, &ssk, 1, NULL, 0);
                        /* This sample changes probe order only. The real lookup
                         * below checks MVCC visibility before reporting a hit. */
                        while (index_getnext_tid(sscan, ForwardScanDirection) != NULL) {
                            CHECK_FOR_INTERRUPTS();
                            hits++;
                        }
                        index_endscan(sscan);
                        index_close(sidx, NoLock);
                    }
                    table_close(stbl, NoLock);
                    prio[oi] -= hits * 16;
                }
                pfree(samp_arr);
                for (int a = 1; a < nsel; a++) { int k = order[a], pk = prio[a], b = a - 1; while (b >= 0 && prio[b] > pk) { order[b + 1] = order[b]; prio[b + 1] = prio[b]; b--; } order[b + 1] = k; prio[b + 1] = pk; }
            }

            for (int oi = 0; oi < nsel && remaining > 0 && (!done || !*done); oi++) {
                CHECK_FOR_INTERRUPTS();
                int p = order[oi];
                Relation table = table_open(parts[p], AccessShareLock);
                if (RelationGetNumberOfBlocks(table) == 0) { table_close(table, NoLock); continue; }
                AttrNumber stored_attribute = get_attnum(parts[p], column);
                AttrNumber part_tier_att = get_attnum(parts[p], "tier");
                bool need_tier_recheck = ((min_tier >= 0 || max_tier >= 0) &&
                    (!is_canon || !min_t || !max_t || min_t[p] < eff_min || max_t[p] > eff_max));
                TupleConversionMap *conversion = lp_pg_tuple_conversion(RelationGetDescr(table), RelationGetDescr(parent));
                TupleTableSlot *projected = conversion ? MakeSingleTupleTableSlot(RelationGetDescr(parent), &TTSOpsVirtual) : NULL;
                Oid primary = pks[p];
                if (!OidIsValid(primary)) primary = lp_pg_fi_find_unique_col_btree(table, stored_attribute);
                if (!OidIsValid(primary)) primary = RelationGetPrimaryKeyIndex(table, false);
                if (!OidIsValid(primary)) ereport(ERROR, (errmsg("Native ID reader: relation partition has no unique ID index")));
                Relation index = index_open(primary, AccessShareLock);
                Oid equality = get_opfamily_member(index->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
                /* The canonical physicality key already contains both fields.
                 * No path, mask or TOAST fetch is needed to scatter tiers. */
                bool tier_key = tier_output && part_tier_att > 0 &&
                    index->rd_index->indnkeyatts >= 2 &&
                    index->rd_index->indkey.values[0] == stored_attribute &&
                    index->rd_index->indkey.values[1] == part_tier_att &&
                    index_can_return(index, 2);
                bool index_only = (presence_only || tier_key) && !need_tier_recheck && index_can_return(index, 1);
                TupleTableSlot *slot = table_slot_create(table, NULL);
                Buffer vmbuffer = InvalidBuffer;
                IndexScanDesc scan = index_beginscan(table, index, snap, NULL, 1, 0);
                if (index_only) scan->xs_want_itup = true;

                for (size_t c0 = 0; c0 < remaining && (!done || !*done);) {
                    size_t c1 = Min(remaining, c0 + array_ids);
                    Datum *values = palloc((Size)(c1 - c0) * sizeof(Datum));
                    for (size_t i = c0; i < c1; i++) values[i - c0] = PointerGetDatum(&rem_ids[i]);
                    ArrayType *wanted = construct_array(values, (int)(c1 - c0), native_id, sizeof(lp_id), false, TYPALIGN_CHAR);
                    pfree(values);
                    ScanKeyData scan_key;
                    ScanKeyEntryInitialize(&scan_key, SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                        index->rd_indcollation[0], get_opcode(equality), PointerGetDatum(wanted));
                    if (unordered_standings && !index_only && !done && (c1 - c0) > 1) {
                        TIDBitmap *pages = tbm_create((size_t)work_mem * 1024, NULL);
                        IndexScanDesc bscan = index_beginscan_bitmap(index, snap, NULL, 1);
                        index_rescan(bscan, &scan_key, 1, NULL, 0);
                        index_getbitmap(bscan, pages);
                        index_endscan(bscan);
                        if (!tbm_is_empty(pages)) {
                            TableScanDesc heap = table_beginscan_bm(table, snap, 0, NULL);
                            heap->st.rs_tbmiterator = tbm_begin_iterate(pages, NULL, InvalidDsaPointer);
                            bool recheck;
                            uint64 lossy = 0, exact = 0;
                            while (table_scan_bitmap_next_tuple(heap, slot, &recheck, &lossy, &exact)) {
                                CHECK_FOR_INTERRUPTS();
                                bool missing;
                                if (need_tier_recheck && part_tier_att != InvalidAttrNumber) {
                                    Datum td = slot_getattr(slot, part_tier_att, &missing);
                                    if (missing) { ExecClearTuple(slot); continue; }
                                    int16 tv = DatumGetInt16(td);
                                    if (tv < eff_min || tv > eff_max) { ExecClearTuple(slot); continue; }
                                }
                                Datum found = slot_getattr(slot, stored_attribute, &missing);
                                if (missing) ereport(ERROR, (errmsg("Native ID reader: null primary ID")));
                                const lp_id *id = (const lp_id *)DatumGetPointer(found);
                                size_t lo = c0, hi = c1;
                                while (lo < hi) {
                                    size_t mid = lo + (hi - lo) / 2;
                                    if (memcmp(rem_ids[mid].b, id->b, sizeof(lp_id)) < 0) lo = mid + 1;
                                    else hi = mid;
                                }
                                if (lo < c1 && lp_id_eq(&rem_ids[lo], id)) {
                                    size_t ui = rem_u[lo];
                                    matched[ui] = true;
                                    TupleTableSlot *row = conversion ? execute_attr_map_slot(conversion->attrMap, slot, projected) : slot;
                                    for (size_t k = spans[ui].begin; k < spans[ui].end; k++)
                                        visit(row, &keys[k], context);
                                    if (projected) ExecClearTuple(projected);
                                }
                                ExecClearTuple(slot);
                            }
                            tbm_end_iterate(&heap->st.rs_tbmiterator);
                            table_endscan(heap);
                        }
                        tbm_free(pages);
                        pfree(wanted);
                        c0 = c1;
                        continue;
                    }
                    index_rescan(scan, &scan_key, 1, NULL, 0);
                    size_t at = c0;
                    if (index_only) {
                        ItemPointer tid;
                        while ((!done || !*done) && (tid = index_getnext_tid(scan, ForwardScanDirection)) != NULL) {
                            CHECK_FOR_INTERRUPTS();
                            BlockNumber block = ItemPointerGetBlockNumber(tid);
                            if (VM_ALL_VISIBLE(table, block, &vmbuffer)) {
                                PredicateLockPage(table, block, snap);
                            } else {
                                if (!index_fetch_heap(scan, slot)) continue;
                                ExecClearTuple(slot);
                            }
                            bool missing = false;
                            Datum found = index_getattr(scan->xs_itup, 1, scan->xs_itupdesc, &missing);
                            if (missing) ereport(ERROR, (errmsg("Native ID reader: null primary ID")));
                            const lp_id *id = (const lp_id *)DatumGetPointer(found);
                            while (at < c1 && memcmp(rem_ids[at].b, id->b, sizeof(lp_id)) < 0) at++;
                            if (at < c1 && lp_id_eq(&rem_ids[at], id)) {
                                size_t ui = rem_u[at];
                                matched[ui] = true;
                                int16 tier = 0;
                                if (tier_key) {
                                    Datum value = index_getattr(scan->xs_itup, 2, scan->xs_itupdesc, &missing);
                                    if (missing) ereport(ERROR, (errmsg("Native ID reader: null tier")));
                                    tier = DatumGetInt16(value);
                                }
                                for (size_t k = spans[ui].begin; k < spans[ui].end && (!done || !*done); k++) {
                                    if (tier_key) {
                                        int16 *out = tier_output + keys[k].ordinal - 1;
                                        if (*out < 0 || tier < *out) *out = tier;
                                    } else visit(NULL, &keys[k], context);
                                }
                            }
                        }
                    } else {
                        while ((!done || !*done) && index_getnext_slot(scan, ForwardScanDirection, slot)) {
                            CHECK_FOR_INTERRUPTS(); bool missing;
                            if (need_tier_recheck && part_tier_att != InvalidAttrNumber) {
                                Datum td = slot_getattr(slot, part_tier_att, &missing);
                                if (missing) { ExecClearTuple(slot); continue; }
                                int16 tv = DatumGetInt16(td);
                                if (tv < eff_min || tv > eff_max) { ExecClearTuple(slot); continue; }
                            }
                            Datum found = slot_getattr(slot, stored_attribute, &missing);
                            if (missing) ereport(ERROR, (errmsg("Native ID reader: null primary ID")));
                            const lp_id *id = (const lp_id *)DatumGetPointer(found);
                            TupleTableSlot *row = conversion ? execute_attr_map_slot(conversion->attrMap, slot, projected) : slot;
                            while (at < c1 && memcmp(rem_ids[at].b, id->b, sizeof(lp_id)) < 0) at++;
                            if (at < c1 && lp_id_eq(&rem_ids[at], id)) {
                                size_t ui = rem_u[at];
                                matched[ui] = true;
                                for (size_t k = spans[ui].begin; k < spans[ui].end && (!done || !*done); k++)
                                    visit(row, &keys[k], context);
                            }
                            if (projected) ExecClearTuple(projected);
                            ExecClearTuple(slot);
                        }
                    }
                    pfree(wanted);
                    c0 = c1;
                }

                index_endscan(scan);

                if (vmbuffer != InvalidBuffer) ReleaseBuffer(vmbuffer);
                ExecDropSingleTupleTableSlot(slot);
                if (projected) { ExecDropSingleTupleTableSlot(projected); free_conversion_map(conversion); }
                index_close(index, NoLock);
                table_close(table, NoLock);

                size_t keep = 0;
                for (size_t i = 0; i < remaining; i++) {
                    if (!matched[rem_u[i]]) {
                        rem_ids[keep] = rem_ids[i];
                        rem_u[keep] = rem_u[i];
                        keep++;
                    }
                }
                remaining = keep;
            }
        } PG_FINALLY(); {
            pfree(spans); pfree(rem_ids); pfree(rem_u); pfree(matched);
        } PG_END_TRY();
        return;
    }

    PartitionDesc partitions = key ? RelationGetPartitionDesc(parent, true) : NULL;
    for (size_t i = 0; i < count; i++) keys[i].partition = lp_pg_enrichment_partition(target, key, partitions, PointerGetDatum(&keys[i].id));
    lp_sort(keys, (size_t)count, sizeof(*keys), lp_pg_fi_presence_order);
    Snapshot snap = GetActiveSnapshot();
    for (size_t p_begin = 0; p_begin < count && (!done || !*done);) {
        CHECK_FOR_INTERRUPTS(); size_t p_end = p_begin + 1;
        while (p_end < count && keys[p_end].partition == keys[p_begin].partition) p_end++;
        Relation table = table_open(keys[p_begin].partition, AccessShareLock);
        AttrNumber stored_attribute = get_attnum(RelationGetRelid(table), column);
        TupleConversionMap *conversion = lp_pg_tuple_conversion(RelationGetDescr(table), RelationGetDescr(parent));
        TupleTableSlot *projected = conversion ? MakeSingleTupleTableSlot(RelationGetDescr(parent), &TTSOpsVirtual) : NULL;
        Oid primary = RelationGetPrimaryKeyIndex(table, false);
        if (!OidIsValid(primary)) ereport(ERROR, (errmsg("Native ID reader: relation has no primary index")));
        Relation index = index_open(primary, AccessShareLock);
        Oid equality = get_opfamily_member(index->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
        TupleDesc tdesc = RelationGetDescr(table);
        bool index_only = presence_only && index_can_return(index, 1);
        /* Generic covering index-only scan: when every live column of `table` is
         * fixed-width plain and returnable directly from `index` (e.g. consensus
         * PRIMARY KEY (claim) INCLUDE (rating, deviation, volatility, matches)),
         * stream sorted index tuples on VM_ALL_VISIBLE pages without heap I/O or
         * TIDBitmap overhead, falling back to index_fetch_heap on non-all-visible
         * pages for exact MVCC visibility. */
        bool covering_index = false;
        AttrNumber *cover_att = NULL;
        if (!presence_only && index->rd_index && tdesc->natts > 0 && tdesc->natts <= 32) {
            cover_att = palloc0(sizeof(AttrNumber) * (size_t)tdesc->natts);
            covering_index = true;
            for (int a = 0; a < tdesc->natts; a++) {
                Form_pg_attribute attr = TupleDescAttr(tdesc, a);
                if (attr->attisdropped) continue;
                if (attr->attlen <= 0) { covering_index = false; break; }
                AttrNumber found_k = InvalidAttrNumber;
                for (int k = 0; k < index->rd_index->indnatts; k++) {
                    if (index->rd_index->indkey.values[k] == (AttrNumber)(a + 1) &&
                        index_can_return(index, k + 1)) {
                        found_k = (AttrNumber)(k + 1);
                        break;
                    }
                }
                if (found_k == InvalidAttrNumber) { covering_index = false; break; }
                cover_att[a] = found_k;
            }
            if (!covering_index) { pfree(cover_att); cover_att = NULL; }
        }
        IndexScanDesc scan = index_beginscan(table, index, snap, NULL, 1, 0);
        if (index_only || covering_index) scan->xs_want_itup = true;
        TupleTableSlot *slot = table_slot_create(table, NULL);
        TupleTableSlot *vslot = covering_index ? MakeSingleTupleTableSlot(tdesc, &TTSOpsVirtual) : NULL;
        Buffer vmbuffer = InvalidBuffer;
        /* The PostgreSQL array representation bounds one index search, not
         * the admitted frontier. Rescan the open partition handle in chunks. */
        for (size_t begin = p_begin; begin < p_end && (!done || !*done);) {
            CHECK_FOR_INTERRUPTS();
            size_t end = Min(p_end, begin + array_ids);
            Datum *values = palloc((Size)(end - begin) * sizeof(Datum));
            int nvals = 0;
            for (size_t i = begin; i < end; i++) {
                if (i == begin || !lp_id_eq(&keys[i].id, &keys[i - 1].id))
                    values[nvals++] = PointerGetDatum(&keys[i].id);
            }
            ArrayType *wanted = construct_array(values, nvals, native_id, sizeof(lp_id), false, TYPALIGN_CHAR);
            pfree(values);
            ScanKeyData scan_key;
            ScanKeyEntryInitialize(&scan_key, SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                index->rd_indcollation[0], get_opcode(equality), PointerGetDatum(wanted));
            if(unordered_standings && !covering_index && nvals>1){
                lp_pg_fi_claim_bitmap(table,index,snap,&scan_key,stored_attribute,keys,begin,end,
                                conversion,projected,slot,visit,context);
                pfree(wanted);
                begin=end;
                continue;
            }
            index_rescan(scan, &scan_key, 1, NULL, 0);
            size_t at = begin;
            if (index_only) {
                ItemPointer tid;
                while ((!done || !*done) && (tid = index_getnext_tid(scan, ForwardScanDirection)) != NULL) {
                    CHECK_FOR_INTERRUPTS();
                    if (!VM_ALL_VISIBLE(table, ItemPointerGetBlockNumber(tid), &vmbuffer)) {
                        if (!index_fetch_heap(scan, slot)) continue;
                        ExecClearTuple(slot);
                    }
                    bool missing = false;
                    Datum found = index_getattr(scan->xs_itup, 1, scan->xs_itupdesc, &missing);
                    if (missing) ereport(ERROR, (errmsg("Native ID reader: null primary ID")));
                    const lp_id *id = (const lp_id *)DatumGetPointer(found);
                    while (at < end && memcmp(keys[at].id.b, id->b, sizeof(lp_id)) < 0) at++;
                    while (at < end && lp_id_eq(&keys[at].id, id)) {
                        visit(NULL, &keys[at++], context);
                    }
                }
            } else if (covering_index) {
                ItemPointer tid;
                uint64 vm_hits = 0, heap_fetches = 0;
                Oid part_relid = RelationGetRelid(table);
                while ((!done || !*done) && (tid = index_getnext_tid(scan, ForwardScanDirection)) != NULL) {
                    CHECK_FOR_INTERRUPTS();
                    TupleTableSlot *use_slot;
                    if (VM_ALL_VISIBLE(table, ItemPointerGetBlockNumber(tid), &vmbuffer)) {
                        vm_hits++;
                        ExecClearTuple(vslot);
                        for (int a = 0; a < tdesc->natts; a++) {
                            if (TupleDescAttr(tdesc, a)->attisdropped) {
                                vslot->tts_isnull[a] = true;
                                vslot->tts_values[a] = (Datum)0;
                            } else {
                                vslot->tts_values[a] = index_getattr(scan->xs_itup, cover_att[a],
                                                                     scan->xs_itupdesc, &vslot->tts_isnull[a]);
                            }
                        }
                        vslot->tts_tid = *tid;
                        vslot->tts_tableOid = part_relid;
                        ExecStoreVirtualTuple(vslot);
                        use_slot = vslot;
                    } else {
                        heap_fetches++;
                        if (!index_fetch_heap(scan, slot)) continue;
                        use_slot = slot;
                    }
                    bool missing = false;
                    Datum found = slot_getattr(use_slot, stored_attribute, &missing);
                    if (missing) ereport(ERROR, (errmsg("Native ID reader: null primary ID")));
                    const lp_id *id = (const lp_id *)DatumGetPointer(found);
                    TupleTableSlot *row = conversion ? execute_attr_map_slot(conversion->attrMap, use_slot, projected) : use_slot;
                    while (at < end && memcmp(keys[at].id.b, id->b, sizeof(lp_id)) < 0) at++;
                    while (at < end && lp_id_eq(&keys[at].id, id)) {
                        visit(row, &keys[at++], context);
                    }
                    if (projected) ExecClearTuple(projected);
                    if (use_slot == slot) ExecClearTuple(slot);
                }
                if (vslot) ExecClearTuple(vslot);
                elog(DEBUG1, "Laplace covering index-only %s keys=%zu vm_hits=" UINT64_FORMAT " heap_fetches=" UINT64_FORMAT,
                     RelationGetRelationName(table), end - begin, vm_hits, heap_fetches);
            } else {
                while ((!done || !*done) && index_getnext_slot(scan, ForwardScanDirection, slot)) {
                    CHECK_FOR_INTERRUPTS(); bool missing;
                    Datum found = slot_getattr(slot, stored_attribute, &missing);
                    if (missing) ereport(ERROR, (errmsg("Native ID reader: null primary ID")));
                    const lp_id *id = (const lp_id *)DatumGetPointer(found);
                    TupleTableSlot *row = conversion ? execute_attr_map_slot(conversion->attrMap, slot, projected) : slot;
                    while (at < end && memcmp(keys[at].id.b, id->b, sizeof(lp_id)) < 0) at++;
                    while (at < end && lp_id_eq(&keys[at].id, id)) {
                        visit(row, &keys[at++], context);
                    }
                    if (projected) ExecClearTuple(projected);
                    ExecClearTuple(slot);
                }
            }
            pfree(wanted);
            begin = end;
        }
        if (vmbuffer != InvalidBuffer) ReleaseBuffer(vmbuffer);
        if (vslot) ExecDropSingleTupleTableSlot(vslot);
        if (cover_att) pfree(cover_att);
        ExecDropSingleTupleTableSlot(slot); index_endscan(scan);
        if (projected) { ExecDropSingleTupleTableSlot(projected); free_conversion_map(conversion); }
        index_close(index, NoLock); table_close(table, NoLock); p_begin = p_end;
    }
}

void lp_pg_fi_indexed_keys_until(Relation parent,const char *column,PresenceKey *keys,size_t count,
                                 NativeKeyVisit visit,void *context,const bool *done,bool presence_only)
{
    indexed_keys_until(parent,column,keys,count,visit,context,done,presence_only,false,-1,-1,NULL);
}

void lp_pg_fi_indexed_tiers(Relation parent,const char *column,PresenceKey *keys,size_t count,
                            NativeKeyVisit visit,void *context,int16 *tiers)
{
    indexed_keys_until(parent,column,keys,count,visit,context,NULL,false,false,-1,-1,tiers);
}

void lp_pg_standing_keys(Relation parent,const char *column,PresenceKey *keys,size_t count,
                         NativeKeyVisit visit,void *context)
{
    indexed_keys_until(parent,column,keys,count,visit,context,NULL,false,true,-1,-1,NULL);
}

void lp_pg_indexed_keys(Relation parent, const char *column, PresenceKey *keys, size_t count,
                        NativeKeyVisit visit, void *context)
{
    lp_pg_fi_indexed_keys_until(parent, column, keys, count, visit, context, NULL, false);
}

/* Reuse GIN's acquired row locations after standing qualification. Sorting by
 * the same partition/ID key as indexed_keys preserves its visit/fan order.
 * Parent ACL/RLS checks and child locks were established before nomination;
 * the original active snapshot remains authoritative for heap visibility. */
void lp_pg_acquired_rows(Relation parent, PresenceKey *keys, size_t count, lp_idmap *carriers,
                         NativeKeyVisit visit, void *context, const bool *done)
{
    for (size_t i = 0; i < count; i++) {
        const CarrierLocation *location = lp_idmap_at(carriers, (size_t)keys[i].ordinal - 1);
        if (!OidIsValid(location->partition) || !ItemPointerIsValid(&location->tuple))
            ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION), errmsg("Native acquired carrier has no row location")));
        keys[i].partition = location->partition;
    }
    lp_sort(keys, count, sizeof(*keys), lp_pg_fi_presence_order);
    Snapshot snapshot = GetActiveSnapshot();
    for (size_t begin = 0; begin < count && (!done || !*done);) {
        size_t end = begin + 1; while (end < count && keys[end].partition == keys[begin].partition) end++;
        Relation table = table_open(keys[begin].partition, AccessShareLock);
        TupleConversionMap *conversion = lp_pg_tuple_conversion(RelationGetDescr(table), RelationGetDescr(parent));
        TupleTableSlot *projected = conversion ? MakeSingleTupleTableSlot(RelationGetDescr(parent), &TTSOpsVirtual) : NULL;
        TupleTableSlot *slot = table_slot_create(table, NULL);
        AttrNumber identity = get_attnum(RelationGetRelid(table), "entity");
        for (size_t i = begin; i < end && (!done || !*done); i++) {
            CHECK_FOR_INTERRUPTS();
            const CarrierLocation *location = lp_idmap_at(carriers, (size_t)keys[i].ordinal - 1);
            ItemPointerData tuple = location->tuple;
            if (!table_tuple_fetch_row_version(table, &tuple, snapshot, slot))
                ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION), errmsg("Native acquired carrier lost its snapshot-visible row")));
            bool missing; Datum id = slot_getattr(slot, identity, &missing);
            if (missing || !lp_id_eq((const lp_id *)DatumGetPointer(id), &keys[i].id))
                ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION), errmsg("Native acquired carrier identity changed")));
            TupleTableSlot *row = conversion ? execute_attr_map_slot(conversion->attrMap, slot, projected) : slot;
            visit(row, keys + i, context);
            if (projected) ExecClearTuple(projected);
            ExecClearTuple(slot);
        }
        ExecDropSingleTupleTableSlot(slot);
        if (projected) { ExecDropSingleTupleTableSlot(projected); free_conversion_map(conversion); }
        table_close(table, NoLock); begin = end;
    }
}

void lp_pg_fi_presence_visit(TupleTableSlot *slot, const PresenceKey *key, void *context)
{
    (void)slot;
    PresenceOutput *out = context;
    Datum row[2] = {id_datum(&key->id), Int64GetDatum(key->ordinal)}; bool nulls[2] = {false, false};
    set_put(out->fcinfo, out->output, out->descriptor, row, nulls); pfree(DatumGetPointer(row[0]));
}

void lp_pg_presence_keys(FunctionCallInfo fcinfo, Tuplestorestate *output, TupleDesc descriptor,
                         Relation parent, const char *column, PresenceKey *keys, int count)
{
    PresenceOutput out = {fcinfo, output, descriptor};
    lp_pg_fi_indexed_keys_until(parent, column, keys, (size_t)count, lp_pg_fi_presence_visit, &out, NULL, true);
}

Relation lp_pg_read_parent(Oid target, const char **column, const char *const *selected, int columns)
{
    Oid schema = lp_pg_schema();
    bool paths = target == get_relname_relid("physicality", schema);
    bool standings = target == get_relname_relid("consensus", schema);
    bool attestations = target == get_relname_relid("attestation", schema);
    if (!paths && !standings && !attestations && target != get_relname_relid("entity", schema))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("Native ID target must be an installed canonical relation")));
    *column = paths ? "entity" : (standings || attestations) ? "claim" : "id";
    Relation parent = table_open(target, AccessShareLock);
    if (check_enable_rls(target, InvalidOid, false) == RLS_ENABLED)
        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED), errmsg("Native presence requires a canonical shared relation without active RLS")));
    /* Apply PostgreSQL's parent/column privileges directly. Planning a dummy
     * SELECT for every frontier added an avoidable SQL executor boundary. */
    if (pg_class_aclcheck(target, GetUserId(), ACL_SELECT) != ACLCHECK_OK) {
        int count = columns;
        for (int i = 0; i < count; i++) {
            AclResult allowed = pg_attribute_aclcheck(target, get_attnum(target, selected[i]), GetUserId(), ACL_SELECT);
            if (allowed != ACLCHECK_OK)
                aclcheck_error_col(allowed, OBJECT_TABLE, RelationGetRelationName(parent), selected[i]);
        }
    }
    return parent;
}

Relation lp_pg_presence_parent(Oid target, const char **column, int columns)
{
    const char *selected[] = {target == lp_pg_relation("physicality") ? "entity" : (target == lp_pg_relation("consensus") || target == lp_pg_relation("attestation")) ? "claim" : "id", "path", "mask"};
    return lp_pg_read_parent(target, column, selected, columns);
}

/* Exact stored rows, addressed by the same ID kernel as presence and DAG
 * frontiers. Ordinals belong to the request, including duplicate IDs; absent
 * IDs have no row. Tier-0 cache entries remain virtual until admitted. */
typedef struct {
    PresenceOutput output; AttrNumber attributes[6]; int columns;
    const int16 *synth_tiers; bool synthesize_tier; bool mask_is_256;
} StoredRows;

static void stored_row(TupleTableSlot *slot, const PresenceKey *key, void *context)
{
    StoredRows *out = context; Datum values[7]; bool nulls[7] = {false};
    values[0] = Int64GetDatum(key->ordinal);
    if (out->synthesize_tier) {
        values[1] = slot_getattr(slot, out->attributes[0], &nulls[1]);
        int16 t = out->synth_tiers[key->ordinal - 1];
        if (t >= 0) { values[2] = Int16GetDatum(t); nulls[2] = false; }
        else { values[2] = (Datum)0; nulls[2] = true; }
        values[3] = slot_getattr(slot, out->attributes[1], &nulls[3]);
        values[4] = slot_getattr(slot, out->attributes[2], &nulls[4]);
        values[5] = slot_getattr(slot, out->attributes[3], &nulls[5]);
    } else {
        for (int i = 0; i < out->columns; i++) values[i + 1] = slot_getattr(slot, out->attributes[i], &nulls[i + 1]);
        if (out->mask_is_256 && !nulls[4])
            values[4] = lp_pg_entity_mask_sql(lp_pg_phys_mask_w0(values[4]));
    }
    set_put(out->output.fcinfo, out->output.output, out->output.descriptor, values, nulls);
}

static Datum stored_rows(FunctionCallInfo fcinfo, int kind)
{
    const char *entities_t[] = {"id", "tier", "coord", "hilbert", "mask"};
    const char *entities_nt[] = {"id", "coord", "hilbert", "mask"};
    const char *physicalities[] = {"entity", "tier", "path", "mask"};
    const char *standings[] = {"claim", "rating", "deviation", "volatility", "matches"};
    const char *name = kind == 2 ? "laplace_standings" : kind == 1 ? "laplace_physicalities" : "laplace_entities";
    StoredRows out = {0}; out.output.fcinfo = fcinfo;
    out.output.output = set_begin(fcinfo, name, &out.output.descriptor);
    int count; lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &count);
    if (!count) { pfree(ids); return (Datum)0; }
    Oid target = lp_pg_relation(kind == 2 ? "consensus" : kind == 1 ? "physicality" : "entity"); const char *column;
    bool has_ent_tier = (kind != 0) || (get_attnum(target, "tier") != InvalidAttrNumber);
    const char *const *selected = kind == 2 ? standings : kind == 1 ? physicalities : (has_ent_tier ? entities_t : entities_nt);
    out.columns = (kind == 1 || !has_ent_tier) ? 4 : 5;
    out.synthesize_tier = (kind == 0 && !has_ent_tier);
    int16 *synth_tiers = NULL;
    if (out.synthesize_tier) {
        synth_tiers = palloc_extended((Size)count * sizeof(int16), MCXT_ALLOC_HUGE);
        out.synth_tiers = synth_tiers;
    }
    Relation parent = lp_pg_read_parent(target, &column, selected, out.columns);
    for (int i = 0; i < out.columns; i++) out.attributes[i] = get_attnum(target, selected[i]);
    if (kind == 1 && get_atttype(target, out.attributes[3]) != INT8OID)
        out.mask_is_256 = true;
    PresenceKey *keys = palloc_extended((Size)count * sizeof(*keys), MCXT_ALLOC_HUGE);
    for (int i = 0; i < count; i++) keys[i] = (PresenceKey){.id = ids[i], .ordinal = (int64)i + 1};
    lp_pg_fi_entity_rows(parent, column, keys, (size_t)count, synth_tiers, stored_row, &out);
    if (synth_tiers) pfree(synth_tiers);
    pfree(keys); pfree(ids); table_close(parent, NoLock); return (Datum)0;
}

PG_FUNCTION_INFO_V1(laplace_entities);
Datum laplace_entities(PG_FUNCTION_ARGS) { return stored_rows(fcinfo, false); }
PG_FUNCTION_INFO_V1(laplace_physicalities);
Datum laplace_physicalities(PG_FUNCTION_ARGS) { return stored_rows(fcinfo, true); }
PG_FUNCTION_INFO_V1(laplace_standings);
Datum laplace_standings(PG_FUNCTION_ARGS) { return stored_rows(fcinfo, 2); }

PG_FUNCTION_INFO_V1(laplace_standings_scoped);
Datum laplace_standings_scoped(PG_FUNCTION_ARGS)
{
    if (PG_ARGISNULL(0)) {
        TupleDesc td;
        set_begin(fcinfo, "laplace_standings_scoped", &td);
        return (Datum)0;
    }
    if (PG_NARGS() < 2 || PG_ARGISNULL(1)) return stored_rows(fcinfo, 2);
    TupleDesc td;
    Tuplestorestate *result = set_begin(fcinfo, "laplace_standings_scoped", &td);
    int nw = 0; lp_id *witnesses = ids_of(PG_GETARG_ARRAYTYPE_P(1), &nw);
    if (!nw) { pfree(witnesses); return (Datum)0; }
    int count = 0; lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &count);
    if (!count) { pfree(ids); pfree(witnesses); return (Datum)0; }
    lp_idmap *solved = lp_idmap_sized(sizeof(lp_standing));
    PG_TRY(); {
        lp_pg_solve_scoped_standings(ids, count, get_fn_expr_argtype(fcinfo->flinfo, 0), witnesses, nw, solved);
        for (int i = 0; i < count; i++) {
            const lp_standing *st = lp_idmap_lookup(solved, &ids[i]);
            if (!st) continue;
            Datum values[6] = {
                Int64GetDatum((int64)i + 1), id_datum(&ids[i]),
                Float8GetDatum(st->rating), Float8GetDatum(st->deviation),
                Float8GetDatum(st->volatility), Int64GetDatum((int64)st->matches)
            };
            bool missing[6] = {false};
            set_put(fcinfo, result, td, values, missing);
            pfree(DatumGetPointer(values[1]));
        }
    } PG_FINALLY(); {
        lp_idmap_free(solved);
        pfree(ids); pfree(witnesses);
    } PG_END_TRY();
    return (Datum)0;
}

typedef struct {
    lp_pg_path_visit visit; void *context; AttrNumber path, mask; MemoryContext tuple_context;
} PathFrontier;

static void path_frontier_visit(TupleTableSlot *slot, const PresenceKey *key, void *context)
{
    PathFrontier *front = context; bool path_null, mask_null;
    Datum path = slot_getattr(slot, front->path, &path_null), mask = (Datum)0;
    mask_null = false; if (front->mask > 0) mask = slot_getattr(slot, front->mask, &mask_null);
    if (path_null || mask_null) ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION), errmsg("Native path frontier: null carrier")));
    MemoryContext previous = MemoryContextSwitchTo(front->tuple_context);
    front->visit(&key->id, path, mask, front->context);
    MemoryContextSwitchTo(previous); MemoryContextReset(front->tuple_context);
}

void lp_pg_lookup_paths_tiers(const lp_id *ids, size_t count, bool masks, int16 min_tier, int16 max_tier,
                              lp_pg_path_visit visit, void *context)
{
    if (!count) return;
    const char *column; Oid target = lp_pg_relation("physicality");
    Relation parent = lp_pg_presence_parent(target, &column, masks ? 3 : 2);
    if (count > MaxAllocHugeSize / sizeof(PresenceKey))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("Native path frontier exceeds addressable memory")));
    PresenceKey *keys = palloc_extended(count * sizeof(*keys), MCXT_ALLOC_HUGE);
    for (size_t i = 0; i < count; i++) keys[i] = (PresenceKey){.id = ids[i], .ordinal = (int64)i + 1};
    PathFrontier front = {visit, context, get_attnum(target, "path"), masks ? get_attnum(target, "mask") : InvalidAttrNumber,
        AllocSetContextCreate(CurrentMemoryContext, "Native path frontier tuple", ALLOCSET_DEFAULT_SIZES)};
    indexed_keys_until(parent, column, keys, count, path_frontier_visit, &front, NULL, false, true, min_tier, max_tier,NULL);
    MemoryContextDelete(front.tuple_context); pfree(keys); table_close(parent, NoLock);
}

void lp_pg_lookup_paths(const lp_id *ids, size_t count, bool masks, lp_pg_path_visit visit, void *context)
{
    lp_pg_lookup_paths_tiers(ids, count, masks, -1, -1, visit, context);
}
