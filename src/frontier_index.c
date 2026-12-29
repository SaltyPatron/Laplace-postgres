/* Partition-routed B-tree primary index kernel, canonical partition directory,
 * stored row readers (laplace_entities, laplace_physicalities, laplace_standings,
 * laplace_standings_scoped), and path frontier lookup (lp_pg_lookup_paths). */
#include "frontier_index_internal.h"
#include "frontier_visibility.h"
#include "frontier_gin_internal.h"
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

/* Shared indexed membership kernel for client frontiers and the final flat
 * overlap verification. Neither path reads coordinates to establish identity. */
static void indexed_keys_until(Relation parent, const char *column, PresenceKey *keys, size_t count,
                               NativeKeyVisit visit, void *context, const bool *done, bool presence_only,
                               bool unordered_standings, int16 min_tier, int16 max_tier,
                               int16 *tier_output, const PgTierMasks *masks)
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
    size_t array_ids = lp_pg_fi_array_ids();

    if (by_tier) {
        bool physical = RelationGetNamespace(parent) == lp_pg_schema() &&
                        strcmp(RelationGetRelationName(parent), "physicality") == 0;
        const lp_tier0_record *t0 = physical ? lp_pg_tier0() : NULL;
        lp_sort(keys, (size_t)count, sizeof(*keys), lp_pg_fi_presence_order);
        UniqueSpan *spans = palloc_extended(count * sizeof(*spans), MCXT_ALLOC_HUGE);
        lp_id *rem_ids = palloc_extended(count * sizeof(lp_id), MCXT_ALLOC_HUGE);
        size_t *rem_u = palloc_extended(count * sizeof(size_t), MCXT_ALLOC_HUGE);
        bool *matched = palloc_extended(count * sizeof(bool), MCXT_ALLOC_HUGE | MCXT_ALLOC_ZERO);
        size_t nu = 0;
        for (size_t i = 0; i < count;) {
            size_t j = i + 1;
            while (j < count && lp_id_eq(&keys[j].id, &keys[i].id)) j++;
            /* Leaves have a known altitude but no path, mask or stored
             * presence row. Never pass a synthetic tuple to a visitor. */
            CHECK_FOR_INTERRUPTS();
            if (t0 && lp_tier0_codepoint(t0, &keys[i].id) >= 0) {
                if (tier_output && min_tier <= 0 && !masks)
                    for (size_t k = i; k < j; k++) tier_output[keys[k].ordinal - 1] = 0;
                i = j;
                continue;
            }
            spans[nu] = (UniqueSpan){i, j};
            rem_ids[nu] = keys[i].id;
            rem_u[nu] = nu;
            nu++;
            i = j;
        }

        if (!nu) {
            pfree(spans); pfree(rem_ids); pfree(rem_u); pfree(matched);
            return;
        }

        PartitionDesc pd = RelationGetPartitionDesc(parent, true);
        const char *relname = RelationGetRelationName(parent);
        bool is_canon = (RelationGetNamespace(parent) == lp_pg_schema() &&
                         (strcmp(relname, "entity") == 0 || strcmp(relname, "physicality") == 0));
        const Oid *parts = NULL, *pks = NULL;
        const int16 *min_t = NULL, *max_t = NULL;
        int nparts = 0, nsel = 0;
        Oid local_parts[256], local_pks[256];
        int order[256];
        int16 eff_min = min_tier >= 0 ? min_tier : PG_INT16_MIN;
        int16 eff_max = max_tier >= 0 ? max_tier : PG_INT16_MAX;
        if (is_canon) {
            nparts = lp_pg_canonical_partitions(relname, &parts, &pks, NULL, NULL);
            (void)lp_pg_canonical_tier_bounds(relname, &min_t, &max_t);
            for (int p = 0; p < nparts; p++) {
                if ((min_tier >= 0 && max_t[p] < eff_min) || (max_tier >= 0 && min_t[p] > eff_max)) continue;
                if (physical && max_t[p] == 0 && (min_tier != 0 || max_tier != 0)) continue;
                /* Visit the lowest admissible altitude first. Even a sample
                 * of a later tier is an extra index scan on resolved keys. */
                int at = nsel++;
                while (at > 0 && min_t[order[at - 1]] > min_t[p]) {
                    order[at] = order[at - 1];
                    at--;
                }
                order[at] = p;
            }
        } else {
            nparts = pd ? pd->nparts : 0;
            if (nparts > 256) ereport(ERROR, (errmsg("Native tier presence: too many partitions (%d)", nparts)));
            for (int p = 0; p < nparts; p++) { local_parts[p] = pd->oids[p]; local_pks[p] = InvalidOid; order[p] = p; }
            parts = local_parts; pks = local_pks; nsel = nparts;
        }

        size_t remaining = nu;
        Snapshot snap = GetActiveSnapshot();
        PG_TRY(); {
            for (int oi = 0; oi < nsel && remaining > 0 && (!done || !*done); oi++) {
                CHECK_FOR_INTERRUPTS();
                int p = order[oi];
                Relation table = table_open(parts[p], AccessShareLock);
                if (RelationGetNumberOfBlocks(table) == 0) { table_close(table, NoLock); continue; }
                AttrNumber stored_attribute = get_attnum(parts[p], column);
                AttrNumber part_tier_att = get_attnum(parts[p], "tier");
                AttrNumber mask_att = masks ? get_attnum(parts[p], "mask") : InvalidAttrNumber;
                if (masks && mask_att == InvalidAttrNumber)
                    ereport(ERROR, (errmsg("Missing physicality mask for tier selection")));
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
                bool index_only = !masks && (presence_only || tier_key) && (!need_tier_recheck || tier_key) && index_can_return(index, 1);
                TupleTableSlot *slot = table_slot_create(table, NULL);
                PgVisibilityPins vmbuffer = lp_pg_vm_pins(table,index_only && remaining>1);
                IndexScanDesc scan = index_beginscan(table, index, snap, NULL, 1, 0);
                if (index_only) scan->xs_want_itup = true;

                bool bitmap = unordered_standings && !index_only && remaining > 1;
                if (bitmap) {
                    PgTierScatter tiers = {rem_ids, rem_u, spans, matched,
                        need_tier_recheck ? part_tier_att : InvalidAttrNumber, eff_min, eff_max};
                    lp_pg_fi_batch_bitmap(table, index, snap, native_id, stored_attribute,
                                          keys, remaining, &tiers, conversion, projected, slot, visit, context, done, NULL);
                }
                for (size_t c0 = 0; !bitmap && c0 < remaining && (!done || !*done);) {
                    size_t c1 = Min(remaining, c0 + array_ids);
                    lp_pg_fi_read_ahead(index, NULL, rem_ids + c0, c1 - c0);
                    Datum *values = palloc((Size)(c1 - c0) * sizeof(Datum));
                    for (size_t i = c0; i < c1; i++) values[i - c0] = PointerGetDatum(&rem_ids[i]);
                    ArrayType *wanted = construct_array(values, (int)(c1 - c0), native_id, sizeof(lp_id), false, TYPALIGN_CHAR);
                    pfree(values);
                    ScanKeyData scan_key;
                    ScanKeyEntryInitialize(&scan_key, SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                        index->rd_indcollation[0], get_opcode(equality), PointerGetDatum(wanted));
                    index_rescan(scan, &scan_key, 1, NULL, 0);
                    size_t at = c0;
                    if (index_only) {
                        ItemPointer tid;
                        while ((!done || !*done) && (tid = index_getnext_tid(scan, ForwardScanDirection)) != NULL) {
                            CHECK_FOR_INTERRUPTS();
                            BlockNumber block = ItemPointerGetBlockNumber(tid);
                            if (lp_pg_vm_visible(table, block, &vmbuffer)) {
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
                                int16 tier = 0;
                                if (tier_key) {
                                    Datum value = index_getattr(scan->xs_itup, 2, scan->xs_itupdesc, &missing);
                                    if (missing) ereport(ERROR, (errmsg("Native ID reader: null tier")));
                                    tier = DatumGetInt16(value);
                                    if (tier < eff_min || tier > eff_max) continue;
                                }
                                matched[ui] = true;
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
                            if (masks) {
                                Datum mask = slot_getattr(slot, mask_att, &missing);
                                if (missing) ereport(ERROR, (errmsg("Missing physicality mask for tier selection")));
                                if (!lp_pg_gin_mask_matches(mask, &masks->required) ||
                                    !lp_pg_gin_mask_allowed(mask, &masks->forbidden)) {
                                    ExecClearTuple(slot);
                                    continue;
                                }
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

                lp_pg_vm_end(&vmbuffer);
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
        PgVisibilityPins vmbuffer = lp_pg_vm_pins(table,(index_only || covering_index) && p_end-p_begin>1);
        bool bitmap = unordered_standings && !index_only && !covering_index && p_end - p_begin > 1;
        if (bitmap)
            lp_pg_fi_batch_bitmap(table, index, snap, native_id, stored_attribute, keys + p_begin,
                                  p_end - p_begin, NULL, conversion, projected, slot, visit, context, done, NULL);
        for (size_t begin = p_begin; !bitmap && begin < p_end && (!done || !*done);) {
            CHECK_FOR_INTERRUPTS();
            size_t end = Min(p_end, begin + array_ids);
            lp_pg_fi_read_ahead(index, keys + begin, NULL, end - begin);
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
            index_rescan(scan, &scan_key, 1, NULL, 0);
            size_t at = begin;
            if (index_only) {
                ItemPointer tid;
                while ((!done || !*done) && (tid = index_getnext_tid(scan, ForwardScanDirection)) != NULL) {
                    CHECK_FOR_INTERRUPTS();
                    if (!lp_pg_vm_visible(table, ItemPointerGetBlockNumber(tid), &vmbuffer)) {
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
                    if (lp_pg_vm_visible(table, ItemPointerGetBlockNumber(tid), &vmbuffer)) {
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
        lp_pg_vm_end(&vmbuffer);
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
    indexed_keys_until(parent,column,keys,count,visit,context,done,presence_only,false,-1,-1,NULL,NULL);
}

void lp_pg_indexed_keys_tiers(Relation parent, const char *column, PresenceKey *keys, size_t count,
                              int16 min_tier, int16 max_tier, NativeKeyVisit visit, void *context)
{
    indexed_keys_until(parent, column, keys, count, visit, context, NULL, false, false,
                       min_tier, max_tier, NULL, NULL);
}

typedef struct { AttrNumber a_tier; int16 *tiers; } TierOut;
static void entity_tier_visit(TupleTableSlot *slot, const PresenceKey *key, void *context)
{
    TierOut *out = context; bool nt = false;
    Datum dt = slot_getattr(slot, out->a_tier, &nt);
    if (!nt) {
        int16 t = DatumGetInt16(dt);
        if (out->tiers[key->ordinal - 1] < 0 || t < out->tiers[key->ordinal - 1])
            out->tiers[key->ordinal - 1] = t;
    }
}

void lp_pg_fi_match_tiers(Relation parent, const char *column, PresenceKey *keys, size_t count,
                          int16 min_tier, int16 max_tier, int16 *tiers, const PgTierMasks *masks)
{
    TierOut out = {get_attnum(RelationGetRelid(parent), "tier"), tiers};
    indexed_keys_until(parent, column, keys, count, entity_tier_visit, &out, NULL, false, false,
                       min_tier, max_tier, tiers, masks);
}

void lp_pg_standing_keys(Relation parent,const char *column,PresenceKey *keys,size_t count,
                         NativeKeyVisit visit,void *context)
{
    indexed_keys_until(parent,column,keys,count,visit,context,NULL,false,true,-1,-1,NULL,NULL);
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
    const int16 *synth_tiers; bool synthesize_tier;
    bool bounded; int16 lo,hi;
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
        if (out->bounded && (nulls[2] || DatumGetInt16(values[2])<out->lo || DatumGetInt16(values[2])>out->hi)) return;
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
    if (kind==1 && PG_NARGS()==3) {
        out.bounded=true;
        out.lo=PG_ARGISNULL(1)?0:PG_GETARG_INT16(1);
        out.hi=PG_ARGISNULL(2)?PG_INT16_MAX:PG_GETARG_INT16(2);
        if (out.lo<0 || out.hi<out.lo)
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_physicalities: invalid tier range")));
        if (PG_ARGISNULL(0)) return (Datum)0;
    }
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
    PresenceKey *keys = palloc_extended((Size)count * sizeof(*keys), MCXT_ALLOC_HUGE);
    for (int i = 0; i < count; i++) keys[i] = (PresenceKey){.id = ids[i], .ordinal = (int64)i + 1};
    if (out.bounded) lp_pg_indexed_keys_tiers(parent,column,keys,(size_t)count,out.lo,out.hi,stored_row,&out);
    else lp_pg_fi_entity_rows(parent, column, keys, (size_t)count, synth_tiers, stored_row, &out);
    if (synth_tiers) pfree(synth_tiers);
    pfree(keys); pfree(ids); table_close(parent, NoLock); return (Datum)0;
}

/* A request can contain the same identity at several altitudes. Group
 * probes by the supplied tier and scatter by the original ordinal. */
static int path_tier_order(const void *a,const void *b,void *ctx)
{
    const PresenceKey *x=a,*y=b;
    const int16 *tiers=ctx;
    int delta=(int)tiers[x->ordinal-1]-(int)tiers[y->ordinal-1];
    return delta ? delta : lp_pg_fi_presence_order(a,b);
}

typedef struct {
    AttrNumber tier,mask;
    const int16 *tiers;
    lp_mask256 *masks;
    bool *found;
} PathMaskBatch;

static void scatter_path_mask(TupleTableSlot *slot,const PresenceKey *key,void *context)
{
    PathMaskBatch *out=context;
    size_t i=(size_t)key->ordinal-1;
    bool missing;
    Datum tier=slot_getattr(slot,out->tier,&missing);
    if (missing || DatumGetInt16(tier)!=out->tiers[i]) return;
    Datum mask=slot_getattr(slot,out->mask,&missing);
    if (missing) elog(ERROR,"null physicality mask");
    out->masks[i]=lp_pg_phys_mask256(mask);
    out->found[i]=true;
}

void lp_pg_read_path_masks(const lp_id *ids,const int16 *tiers,size_t n,lp_mask256 *masks,bool *found)
{
    if (!n) return;
    PresenceKey *keys=palloc_extended(n*sizeof(*keys),MCXT_ALLOC_HUGE);
    for (size_t i=0;i<n;i++) {
        if (tiers[i]<0)
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                           errmsg("laplace_path_masks: negative tier at input %zu",i+1)));
        keys[i]=(PresenceKey){.id=ids[i],.ordinal=(int64)i+1};
        found[i]=false;
    }
    qsort_arg(keys,n,sizeof(*keys),path_tier_order,(void *)tiers);
    Oid target=lp_pg_relation("physicality");
    const char *column,*columns[]={"entity","tier","mask"};
    Relation rel=lp_pg_read_parent(target,&column,columns,3);
    PathMaskBatch out={get_attnum(target,"tier"),get_attnum(target,"mask"),tiers,masks,found};
    for (size_t i=0;i<n;) {
        CHECK_FOR_INTERRUPTS();
        int16 t=tiers[keys[i].ordinal-1];
        size_t end=i+1;
        while (end<n && tiers[keys[end].ordinal-1]==t) end++;
        lp_pg_indexed_keys_tiers(rel,column,keys+i,end-i,t,t,scatter_path_mask,&out);
        i=end;
    }
    table_close(rel,NoLock);
    pfree(keys);
}

PG_FUNCTION_INFO_V1(laplace_path_masks);
Datum laplace_path_masks(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *result=set_begin(fcinfo,"laplace_path_masks",&td);
    int n;
    lp_id *ids=ids_of(PG_GETARG_ARRAYTYPE_P(0),&n);
    ArrayType *a=PG_GETARG_ARRAYTYPE_P(1);
    if (ARR_NDIM(a)>1 || ARR_HASNULL(a) || ArrayGetNItems(ARR_NDIM(a),ARR_DIMS(a))!=n)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                       errmsg("laplace_path_masks: expected a tier for every identity")));
    int16 *tiers=(int16 *)ARR_DATA_PTR(a);
    lp_mask256 *masks=palloc_array(lp_mask256,n);
    bool *found=palloc_array(bool,n);
    lp_pg_read_path_masks(ids,tiers,(size_t)n,masks,found);
    for (int i=0;i<n;i++) {
        if (!found[i]) continue;
        Datum row[]={Int64GetDatum((int64)i+1),Int16GetDatum(tiers[i]),PointerGetDatum(masks+i)};
        bool nulls[3]={false};
        set_put(fcinfo,result,td,row,nulls);
    }
    pfree(masks);pfree(found);pfree(ids);
    return (Datum)0;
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

typedef struct { struct varlena *path; lp_mask256 mask; } OrderedPath;
typedef struct {
    lp_pg_path_visit visit; void *context; AttrNumber path, mask; MemoryContext tuple_context;
    AttrNumber tier; lp_idmap *tiers;
    OrderedPath *ordered;
} PathFrontier;

static void path_frontier_visit(TupleTableSlot *slot, const PresenceKey *key, void *context)
{
    PathFrontier *front = context; bool path_null, mask_null;
    Datum path = slot_getattr(slot, front->path, &path_null), mask = (Datum)0;
    mask_null = false; if (front->mask > 0) mask = slot_getattr(slot, front->mask, &mask_null);
    if (path_null || mask_null) ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION), errmsg("Native path frontier: null carrier")));
    if (front->tiers) {
        bool missing;
        Datum value=slot_getattr(slot,front->tier,&missing);
        if (missing) ereport(ERROR,(errmsg("Native path frontier: null tier")));
        *(int16 *)lp_idmap_get(front->tiers,&key->id,NULL)=DatumGetInt16(value);
    }
    if (front->ordered) {
        /* A bitmap enumerates heap TIDs, and partitions can be probed in
         * sampled cost order. Neither is trajectory order. Keep the on-disk
         * representation (including TOAST pointers) until its ordinal wins. */
        OrderedPath *row=front->ordered+key->ordinal-1;
        struct varlena *raw=(struct varlena *)DatumGetPointer(path);
        Size bytes=VARSIZE_ANY(raw);
        row->path=palloc(bytes);
        memcpy(row->path,raw,bytes);
        if (mask) row->mask=lp_pg_phys_mask256(mask);
        return;
    }
    MemoryContext previous = MemoryContextSwitchTo(front->tuple_context);
    front->visit(&key->id, path, mask, front->context);
    MemoryContextSwitchTo(previous); MemoryContextReset(front->tuple_context);
}

static void lookup_paths_until(const bool *done, lp_idmap *tiers, const lp_id *ids, size_t count, bool masks, int16 min_tier, int16 max_tier,
                              lp_pg_path_visit visit, void *context)
{
    if (!count) return;
    const char *column; Oid target = lp_pg_relation("physicality");
    Relation parent = lp_pg_presence_parent(target, &column, masks ? 3 : 2);
    if (count > MaxAllocHugeSize / sizeof(PresenceKey))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("Native path frontier exceeds addressable memory")));
    PathFrontier front = {visit, context, get_attnum(target, "path"), masks ? get_attnum(target, "mask") : InvalidAttrNumber,
        AllocSetContextCreate(CurrentMemoryContext, "Native path frontier tuple", ALLOCSET_DEFAULT_SIZES),
        tiers ? get_attnum(target,"tier") : InvalidAttrNumber,tiers,NULL};
    /* Only a consumer with an explicit proof of completion can skip a
     * suffix. Start with a page of keys, grow on misses, and scatter back
     * to caller order before offering anything to a stopping consumer. */
    size_t width=count, capacity=count;
    if (done) {
        /* A collection's complete tier vector feeds the next structural
         * ranking. Share the lookup rather than rescanning all its files.
         * Allow up to one heap page of undetoasted data per result. */
        capacity=Max((size_t)1,Min((size_t)work_mem*1024/(BLCKSZ+sizeof(OrderedPath)),
                                   MaxAllocSize/sizeof(OrderedPath)));
        width=tiers ? capacity : Min(capacity,(size_t)BLCKSZ/sizeof(PresenceKey));
    }
    size_t consumed=0;
    while (consumed<count && (!done || !*done)) {
        size_t n=Min(width,count-consumed);
        PresenceKey *keys=palloc_extended(n*sizeof(*keys),MCXT_ALLOC_HUGE);
        for (size_t k=0;k<n;k++) keys[k]=(PresenceKey){.id=ids[consumed+k],.ordinal=(int64)k+1};
        if (done) front.ordered=palloc0_array(OrderedPath,n);
        indexed_keys_until(parent,column,keys,n,path_frontier_visit,&front,NULL,false,true,min_tier,max_tier,NULL,NULL);
        pfree(keys);
        if (done) {
            for (size_t k=0;k<n;k++) {
                OrderedPath *row=front.ordered+k;
                if (!row->path) continue;
                if (!*done) {
                    MemoryContext previous=MemoryContextSwitchTo(front.tuple_context);
                    visit(ids+consumed+k,PointerGetDatum(row->path),masks?PointerGetDatum(&row->mask):0,context);
                    MemoryContextSwitchTo(previous);
                    MemoryContextReset(front.tuple_context);
                }
                pfree(row->path);
            }
            pfree(front.ordered);
            width=Min(capacity,width*2);
        }
        consumed+=n;
    }
    if (done) elog(DEBUG1,"Laplace ordered paths requested=%zu probed=%zu complete=%d",count,consumed,*done);
    MemoryContextDelete(front.tuple_context); table_close(parent, NoLock);
}

void lp_pg_lookup_paths_tiers(const lp_id *ids, size_t count, bool masks, int16 min_tier, int16 max_tier,
                              lp_pg_path_visit visit, void *context)
{
    lookup_paths_until(NULL,NULL,ids,count,masks,min_tier,max_tier,visit,context);
}

void lp_pg_lookup_paths_until(const lp_id *ids, size_t count, bool masks, lp_pg_path_visit visit,
                              void *context, const bool *done, lp_idmap *tiers)
{
    lookup_paths_until(done,tiers,ids,count,masks,-1,-1,visit,context);
}

void lp_pg_lookup_paths(const lp_id *ids, size_t count, bool masks, lp_pg_path_visit visit, void *context)
{
    lp_pg_lookup_paths_tiers(ids, count, masks, -1, -1, visit, context);
}
