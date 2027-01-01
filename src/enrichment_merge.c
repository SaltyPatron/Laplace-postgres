/* Stage-to-canonical bulk merge kernel (laplace_merge_stage). */
#include "enrichment_internal.h"
#include "publication_batch.h"
#include "catalog/partition.h"
#include "portability/instr_time.h"
#include "utils/resowner.h"

typedef struct {
    double heap_ms, pk_ms, btree_ms, gist_ms, gin_ms;
} MergePhaseTiming;

typedef struct {
    lp_id id;
    Oid partition;
    ItemPointerData tid;
    int16 tier;
    lp_mask256 mask;
    int64 hilbert;
    bool hilbert_null;
    bool carrier_null;
    Datum carrier;
    bool present;
} MergeRow;
typedef lp_vec(MergeRow) MergeRowVec;

typedef struct {
    int e_idx, p_idx;
} MergePair;

typedef struct {
    const lp_idmap *pairs;
    const MergeRow *parent;
    const lp_tier0_record *rom;
    lp_idmap *external;
} ChildFrontier;

static bool collect_batch_children(void *context, const lp_ewkb_span *span)
{
    ChildFrontier *f = context;
    for (size_t i = 0; i < span->count; i++) {
        CHECK_FOR_INTERRUPTS();
        double vertex[4];
        lp_id child;
        lp_ewkb_vertex(span, i, vertex);
        lp_xyz_to_id(vertex, &child);
        if (lp_id_eq(&child, &f->parent->id))
            ereport(ERROR, (errcode(ERRCODE_CHECK_VIOLATION),
                            errmsg("publication path references itself")));
        /* A paired new path is supplied by this atomic batch, regardless
         * of input order. A claimed existing path is checked separately. */
        if (lp_idmap_find(f->pairs, &child) >= 0) continue;
        if (lp_tier0_codepoint(f->rom, &child) < 0)
            lp_idmap_put(f->external, &child, NULL);
    }
    return true;
}

/* Both interactive overloads hold the withdrawal lock and a post-lock
 * snapshot. Validate the complete external frontier before writing. Bulk
 * stage partitions are separate transactions and are not a closed batch. */
static void validate_batch_children(const lp_idmap *pairs, const MergeRowVec *paths)
{
    if (!paths->n) return;
    ChildFrontier f = {.pairs=pairs, .rom=lp_pg_tier0(), .external=lp_idmap_new()};
    PG_TRY(); {
        size_t nstored = 0;
        for (size_t i = 0; i < paths->n; i++) {
            f.parent = &paths->v[i];
            if (f.parent->present) nstored++;
            if (!f.parent->carrier_null &&
                !lp_pg_geo_visit(f.parent->carrier, collect_batch_children, &f))
                ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                                errmsg("publication requires a complete ZM path")));
        }
        if (nstored) {
            lp_id *ids = palloc_array(lp_id, nstored);
            int16 *tiers = palloc_array(int16, nstored);
            bool *found = palloc0_array(bool, nstored);
            size_t pos = 0;
            for (size_t i = 0; i < paths->n; i++) {
                const MergeRow *row = &paths->v[i];
                if (!row->present) continue;
                ids[pos] = row->id;
                tiers[pos++] = row->tier;
            }
            lp_pg_present_physicality(ids, tiers, nstored, found);
            for (size_t i = 0; i < nstored; i++)
                if (!found[i])
                    ereport(ERROR, (errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
                                    errmsg("publication presence proof has no matching path at the requested tier")));
            pfree(found); pfree(tiers); pfree(ids);
        }
        size_t n = lp_idmap_count(f.external);
        if (n) {
            int16 *tiers = palloc_array(int16, n);
            lp_pg_lookup_entity_tiers(lp_idmap_keys(f.external), n, tiers);
            for (size_t i = 0; i < n; i++)
                if (tiers[i] <= 0)
                    ereport(ERROR, (errcode(ERRCODE_FOREIGN_KEY_VIOLATION),
                                    errmsg("publication references a non-scalar child without a stored path")));
            pfree(tiers);
        }
    } PG_FINALLY(); {
        lp_idmap_free(f.external);
    } PG_END_TRY();
}

static int merge_insert_hilbert_cmp(const void *a, const void *b)
{
    const MergeRow *x = a, *y = b;
    int c = lp_pg_enr_oid_cmp(&x->partition, &y->partition);
    if (c) return c;
    c = (x->hilbert > y->hilbert) - (x->hilbert < y->hilbert);
    return c ? c : memcmp(x->id.b, y->id.b, sizeof(lp_id));
}

static int merge_insert_id_cmp(const void *a, const void *b)
{
    const MergeRow *x = a, *y = b;
    int c = lp_pg_enr_oid_cmp(&x->partition, &y->partition);
    return c ? c : memcmp(x->id.b, y->id.b, sizeof(lp_id));
}

static int merge_row_ptr_id_cmp(const void *a, const void *b)
{
    const MergeRow *x = *(const MergeRow *const *)a;
    const MergeRow *y = *(const MergeRow *const *)b;
    return memcmp(x->id.b, y->id.b, sizeof(lp_id));
}

static bool stage_load_and_validate(Relation stage_e, Relation stage_p, bytea *entities, bytea *paths,
                                    Oid ent_oid, Oid path_oid,
                                    MemoryContext ctx, MergeRowVec *erows, MergeRowVec *prows)
{
    bool batch = entities != NULL;
    Oid e_oid = batch ? ent_oid : RelationGetRelid(stage_e);
    Oid p_oid = batch ? path_oid : RelationGetRelid(stage_p);
    AttrNumber ea_pres = get_attnum(e_oid, "present"), pa_pres = get_attnum(p_oid, "present");
    if (ea_pres != InvalidAttrNumber && get_atttype(e_oid, ea_pres) != BOOLOID)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("entity presence classification must be boolean")));
    if (pa_pres != InvalidAttrNumber && get_atttype(p_oid, pa_pres) != BOOLOID)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("path presence classification must be boolean")));
    bool use_pres = batch || (ea_pres != InvalidAttrNumber && pa_pres != InvalidAttrNumber);

    AttrNumber ea_id = get_attnum(e_oid, "id"),
               ea_coord = get_attnum(e_oid, "coord"), ea_hilb = get_attnum(e_oid, "hilbert"),
               ea_mask = get_attnum(e_oid, "mask");
    AttrNumber pa_id = get_attnum(p_oid, "entity"), pa_tier = get_attnum(p_oid, "tier"),
               pa_path = get_attnum(p_oid, "path"), pa_mask = get_attnum(p_oid, "mask");
    LpBatchReader *er = NULL, *pr = NULL;
    if (batch) {
        Oid id = get_atttype(ent_oid, ea_id);
        Oid geometry = get_atttype(path_oid, pa_path);
        er = lp_batch_open(entities, 5, (Oid[]){id, geometry, INT8OID, INT8OID, BOOLOID});
        pr = lp_batch_open(paths, 5, (Oid[]){id, INT2OID, geometry, get_atttype(path_oid, pa_mask), BOOLOID});
        ea_id = pa_id = 1;
        ea_coord = pa_tier = 2;
        ea_hilb = pa_path = 3;
        ea_mask = pa_mask = 4;
        ea_pres = pa_pres = 5;
    }
    const lp_highway *hw = lp_pg_highway();
    Snapshot snap = GetActiveSnapshot();
    lp_idmap *pairs = lp_idmap_sized(sizeof(MergePair));
    bool invalid = false;

    PG_TRY(); {
        TableScanDesc es = batch ? NULL : table_beginscan(stage_e, snap, 0, NULL);
        TupleTableSlot *slot = batch ? lp_batch_slot(er) : table_slot_create(stage_e, NULL);
        while (!invalid && (batch ? lp_batch_next(er) : table_scan_getnextslot(es, ForwardScanDirection, slot))) {
            CHECK_FOR_INTERRUPTS();
            bool ni = false, nc = false, nh = false, nm = false, np = false;
            Datum di = slot_getattr(slot, ea_id, &ni);
            Datum dc = slot_getattr(slot, ea_coord, &nc);
            Datum dh = slot_getattr(slot, ea_hilb, &nh);
            Datum dm = slot_getattr(slot, ea_mask, &nm);
            bool pres = false;
            if (use_pres) {
                Datum dp = slot_getattr(slot, ea_pres, &np);
                pres = !np && DatumGetBool(dp);
            }
            lp_mask mask = nm ? 0 : lp_pg_entity_mask(dm), dummy;
            if (ni || nm || !lp_mask_merge_carrier(hw, LP_CARRIER_ROW | LP_CARRIER_ENTITY | LP_CARRIER_OCCURRENCE, mask, 0, &dummy) ||
                (!pres && (nc || nh))) {
                invalid = true; ExecClearTuple(slot); break;
            }
            MergeRow row = {
                .tier = -1, .hilbert = nh ? 0 : DatumGetInt64(dh),
                .hilbert_null = nh, .carrier_null = nc, .present = pres
            };
            lp_mask256_from64(mask, &row.mask);
            memcpy(row.id.b, DatumGetPointer(di), sizeof(lp_id));
            if (!nc) {
                if (batch) {
                    ScopedGeo point = geo_of(dc);
                    if (point.type != 1 || point.p.n != 1)
                        ereport(ERROR, (errcode(ERRCODE_CHECK_VIOLATION), errmsg("expected a PointZM centroid")));
                }
                row.carrier = geo_copy_to(ctx, dc);
            }
            bool fresh = false;
            size_t at = lp_idmap_put(pairs, &row.id, &fresh);
            MergePair *pair = lp_idmap_at(pairs, at);
            if (!fresh) { invalid = true; ExecClearTuple(slot); break; }
            pair->e_idx = (int)erows->n;
            pair->p_idx = -1;
            lp_push(erows, row);
            ExecClearTuple(slot);
        }
        if (batch) lp_batch_close(er);
        else { ExecDropSingleTupleTableSlot(slot); table_endscan(es); }

        /* Align prows strictly by pair->e_idx so erows[i] and prows[i] always refer to
         * the exact same entity regardless of heap page placement (FSM reuse / TOAST /
         * synchronized seqscans) between stage_e and stage_p. */
        if (!invalid && erows->n > 0) {
            lp_vec_reserve(prows, erows->n);
            memset(prows->v, 0, erows->n * sizeof(MergeRow));
        }
        size_t p_seen = 0;

        TableScanDesc ps = batch ? NULL : table_beginscan(stage_p, snap, 0, NULL);
        TupleTableSlot *pslot = batch ? lp_batch_slot(pr) : table_slot_create(stage_p, NULL);
        while (!invalid && (batch ? lp_batch_next(pr) : table_scan_getnextslot(ps, ForwardScanDirection, pslot))) {
            CHECK_FOR_INTERRUPTS();
            bool ni = false, nt = false, nc = false, nm = false, np = false;
            Datum di = slot_getattr(pslot, pa_id, &ni);
            Datum dt = slot_getattr(pslot, pa_tier, &nt);
            Datum dc = slot_getattr(pslot, pa_path, &nc);
            Datum dm = slot_getattr(pslot, pa_mask, &nm);
            bool pres = false;
            if (use_pres) {
                Datum dp = slot_getattr(pslot, pa_pres, &np);
                pres = !np && DatumGetBool(dp);
            }
            int16 tier = nt ? -1 : DatumGetInt16(dt);
            lp_mask256 mask, z, dummy;
            lp_mask256_zero(&z);
            if (nm) lp_mask256_zero(&mask); else mask = lp_pg_phys_mask256(dm);
            if (ni || nt || nm || tier < 1 || tier > 255 || !lp_mask256_merge(hw, &mask, &z, &dummy) ||
                (!pres && nc)) {
                invalid = true; ExecClearTuple(pslot); break;
            }
            MergeRow row = {
                .tier = tier, .mask = mask, .hilbert = 0,
                .hilbert_null = true, .carrier_null = nc, .present = pres
            };
            memcpy(row.id.b, DatumGetPointer(di), sizeof(lp_id));
            if (!nc) {
                row.carrier = geo_copy_to(ctx, dc);
            }
            if (batch && !nc && geo_length(dc) < 2)
                ereport(ERROR, (errcode(ERRCODE_CHECK_VIOLATION), errmsg("expected a composition trajectory")));
            int64 found = lp_idmap_find(pairs, &row.id);
            if (found < 0) { invalid = true; ExecClearTuple(pslot); break; }
            MergePair *pair = lp_idmap_at(pairs, (size_t)found);
            if (pair->p_idx >= 0 || erows->v[pair->e_idx].present != row.present) {
                invalid = true; ExecClearTuple(pslot); break;
            }
            erows->v[pair->e_idx].tier = row.tier;
            row.hilbert = erows->v[pair->e_idx].hilbert;
            pair->p_idx = pair->e_idx;
            prows->v[pair->e_idx] = row;
            p_seen++;
            ExecClearTuple(pslot);
        }
        if (batch) lp_batch_close(pr);
        else { ExecDropSingleTupleTableSlot(pslot); table_endscan(ps); }

        prows->n = p_seen;
        if (!invalid && erows->n != p_seen) invalid = true;
        if (batch && !invalid) validate_batch_children(pairs, prows);
    } PG_FINALLY(); {
        lp_idmap_free(pairs);
    } PG_END_TRY();
    if (invalid)
        ereport(ERROR, (errcode(ERRCODE_CHECK_VIOLATION),
                        errmsg("laplace_merge_stage: duplicate IDs, invalid carriers or unpaired entity/path input")));
    return use_pres;
}

#define MERGE_MULTI_BATCH 2048
#define MERGE_MAX_DEADLOCK_RETRIES 16

static uint64 merge_insert_table(Relation parent, const char *relname, bool is_paths, Oid idtype,
                                 int nparts, const Oid *parts, const Oid *pks,
                                 MergeRow *rows, size_t nrows,
                                 MergeRowVec *concurrent_landed, HTAB *touched_parts,
                                 bool fast_multi, MergePhaseTiming *timing)
{
    (void)relname; (void)idtype;
    if (timing) memset(timing, 0, sizeof(*timing));
    PartitionKey pkey = RelationGetPartitionKey(parent);
    PartitionDesc pdesc = pkey ? RelationGetPartitionDesc(parent, true) : NULL;
    lp_vec(MergeRow) ins = {0};
    for (size_t i = 0; i < nrows; i++) {
        if (!rows[i].present) {
            rows[i].partition = lp_pg_enr_route_canonical_partition(RelationGetRelid(parent), pkey, pdesc, &rows[i].id, rows[i].tier);
            lp_push(&ins, rows[i]);
        }
    }
    if (!ins.n) return 0;
    /* physicality has no Hilbert/GiST index: order by (partition, id) for
     * sequential physicality_pkey insertion. Speculative entity insertion
     * (!fast_multi) must also follow (partition, id) order so concurrent
     * writers (fast_multi entity_pkey pass, speculative insert, and
     * merge_enrich_subset) acquire entity_pkey locks in one global total
     * order and cannot AB-BA deadlock. Exclusive fast_multi entity batches
     * keep (partition, hilbert, id) for heap/GiST locality while sorting
     * entity_pkey by id in Phase 2. */
    lp_sort(ins.v, ins.n, sizeof(MergeRow), (is_paths || !fast_multi) ? merge_insert_id_cmp : merge_insert_hilbert_cmp);

    Oid predicate_parent = is_paths ? lp_pg_relation("physicality_predicates") : InvalidOid;
    uint64 inserted = 0;
    CommandId cid = GetCurrentCommandId(true);
    for (size_t begin = 0; begin < ins.n;) {
        size_t end = begin + 1;
        while (end < ins.n && ins.v[end].partition == ins.v[begin].partition) end++;
        Oid partOid = ins.v[begin].partition;
        Relation part = table_open(partOid, RowExclusiveLock);
        Oid pkOid = lp_pg_enr_find_partition_pk(nparts, parts, pks, part, partOid);
        List *arbiter = list_make1_oid(pkOid);

        EState *estate = CreateExecutorState();
        ResultRelInfo *rri = makeNode(ResultRelInfo);
        InitResultRelInfo(rri, part, 0, NULL, 0);
        ExecOpenIndices(rri, !fast_multi /* speculative */);

        AttrNumber a_id = get_attnum(partOid, is_paths ? "entity" : "id");
        AttrNumber a_tier = get_attnum(partOid, "tier");
        AttrNumber a_carrier = get_attnum(partOid, is_paths ? "path" : "coord");
        AttrNumber a_hilb = is_paths ? InvalidAttrNumber : get_attnum(partOid, "hilbert");
        AttrNumber a_mask = get_attnum(partOid, "mask");
        BulkInsertState bistate = GetBulkInsertState();
        bool part_inserted = false;

        if (fast_multi) {
            int natts = RelationGetDescr(part)->natts;
            size_t npart = end - begin;
            int nslots = (int)Min((size_t)MERGE_MULTI_BATCH, npart);
            TupleTableSlot **slots = palloc(sizeof(TupleTableSlot *) * (size_t)nslots);
            for (int k = 0; k < nslots; k++) slots[k] = table_slot_create(part, NULL);

            bool per_index_ok = (rri->ri_NumIndices > 0);
            for (int idx_i = 0; idx_i < rri->ri_NumIndices && per_index_ok; idx_i++) {
                IndexInfo *ii = rri->ri_IndexRelationInfo[idx_i];
                if (ii->ii_ExclusionOps != NULL) per_index_ok = false;
            }

            PG_TRY(); {
                /* Phase 1: bulk-insert heap tuples and record assigned TIDs. */
                instr_time tp0, tp1;
                INSTR_TIME_SET_CURRENT(tp0);
                for (size_t off = begin; off < end;) {
                    CHECK_FOR_INTERRUPTS();
                    int nbatch = (int)Min((size_t)nslots, end - off);
                    for (int k = 0; k < nbatch; k++) {
                        MergeRow *r = &ins.v[off + (size_t)k];
                        TupleTableSlot *s = slots[k];
                        ExecClearTuple(s);
                        memset(s->tts_isnull, 0, (size_t)natts * sizeof(bool));
                        s->tts_values[a_id - 1] = PointerGetDatum(&r->id);
                        if (a_tier != InvalidAttrNumber) s->tts_values[a_tier - 1] = Int16GetDatum(r->tier);
                        s->tts_values[a_carrier - 1] = r->carrier;
                        if (!is_paths) s->tts_values[a_hilb - 1] = Int64GetDatum(r->hilbert);
                        s->tts_values[a_mask - 1] = is_paths ? PointerGetDatum(&r->mask) : lp_pg_entity_mask_sql(r->mask.w[0]);
                        ExecStoreVirtualTuple(s);
                    }
                    table_multi_insert(part, slots, nbatch, cid, 0, bistate);
                    for (int k = 0; k < nbatch; k++) {
                        ins.v[off + (size_t)k].tid = slots[k]->tts_tid;
                        if (!per_index_ok) {
                            List *recheck = ExecInsertIndexTuples(rri, slots[k], estate, false, false, NULL, NIL, false);
                            list_free(recheck);
                        }
                        ExecClearTuple(slots[k]);
                    }
                    inserted += (uint64)nbatch;
                    part_inserted = true;
                    off += (size_t)nbatch;
                }
                if (part_inserted) table_finish_bulk_insert(part, 0);
                if (timing) {
                    INSTR_TIME_SET_CURRENT(tp1);
                    INSTR_TIME_SUBTRACT(tp1, tp0);
                    timing->heap_ms += INSTR_TIME_GET_MILLISEC(tp1);
                }

                /* Phase 2: populate each live index one at a time in its own
                 * optimal key order (primary key first so any unique collision
                 * aborts before secondary index work, then ascending Hilbert
                 * for entity_hilbert and 4D GiST entity_coord) so sibling
                 * 2+ GB indexes never evict each other from shared_buffers. */
                if (per_index_ok && npart > 0) {
                    Oid predicate_index = is_paths ? index_get_partition(part, predicate_parent) : InvalidOid;
                    if (is_paths && !OidIsValid(predicate_index))
                        ereport(ERROR, (errmsg("missing physicality_predicates partition for %s",
                                                RelationGetRelationName(part))));
                    const MergeRow **ord = palloc(sizeof(const MergeRow *) * npart);
                    const MergeRow **id_ord = NULL;
                    ExprContext *econtext = GetPerTupleExprContext(estate);
                    TupleTableSlot *s = slots[0];
                    for (size_t k = 0; k < npart; k++) ord[k] = &ins.v[begin + k];

                    int *idx_order = palloc(sizeof(int) * (size_t)rri->ri_NumIndices);
                    int norder = 0;
                    for (int i = 0; i < rri->ri_NumIndices; i++)
                        if (RelationGetRelid(rri->ri_IndexRelationDescs[i]) == pkOid)
                            idx_order[norder++] = i;
                    for (int i = 0; i < rri->ri_NumIndices; i++)
                        if (RelationGetRelid(rri->ri_IndexRelationDescs[i]) != pkOid)
                            idx_order[norder++] = i;

                    for (int oi = 0; oi < norder; oi++) {
                        int idx_i = idx_order[oi];
                        Relation indexRel = rri->ri_IndexRelationDescs[idx_i];
                        IndexInfo *indexInfo = rri->ri_IndexRelationInfo[idx_i];
                        if (!indexInfo->ii_ReadyForInserts) continue;
                        instr_time ti0, ti1;
                        INSTR_TIME_SET_CURRENT(ti0);

                        const MergeRow **pass = ord;
                        if (!is_paths && indexRel->rd_rel->relam == BTREE_AM_OID &&
                            indexInfo->ii_NumIndexKeyAttrs >= 1 &&
                            indexInfo->ii_IndexAttrNumbers[0] == a_id && npart > 1) {
                            if (!id_ord) {
                                id_ord = palloc(sizeof(const MergeRow *) * npart);
                                memcpy(id_ord, ord, sizeof(const MergeRow *) * npart);
                                lp_sort(id_ord, npart, sizeof(const MergeRow *), merge_row_ptr_id_cmp);
                            }
                            pass = id_ord;
                        }

                        bool is_entity_mask_gin = (!is_paths && indexRel->rd_rel->relam == GIN_AM_OID &&
                                                   indexInfo->ii_NumIndexKeyAttrs == 1 &&
                                                   indexInfo->ii_IndexAttrNumbers[0] == a_mask);
                        /* Fast C pre-filters for known sparse partial indexes avoid
                         * TupleTableSlot + ExecQual interpreter overhead on 95-100%
                         * of non-matching rows while still confirming matches with
                         * PostgreSQL's compiled ii_PredicateState below. */
                        bool is_atom_hilbert_pred = (!is_paths && indexInfo->ii_Predicate != NIL &&
                                                     indexRel->rd_rel->relam == BTREE_AM_OID &&
                                                     indexInfo->ii_NumIndexKeyAttrs == 2 &&
                                                     indexInfo->ii_IndexAttrNumbers[0] == a_hilb &&
                                                     indexInfo->ii_IndexAttrNumbers[1] == a_id);
                        bool is_file_phys_pred = (is_paths && indexInfo->ii_Predicate != NIL &&
                                                  indexRel->rd_rel->relam == BTREE_AM_OID &&
                                                  indexInfo->ii_NumIndexKeyAttrs == 2 &&
                                                  indexInfo->ii_IndexAttrNumbers[0] == a_id &&
                                                  indexInfo->ii_IndexAttrNumbers[1] == a_tier);
                        bool is_claim_pred = RelationGetRelid(indexRel) == predicate_index &&
                                             indexInfo->ii_Predicate != NIL;
                        bool is_roles_phys_pred = (is_paths && indexInfo->ii_Predicate != NIL &&
                                                   indexRel->rd_rel->relam == GIN_AM_OID &&
                                                   indexInfo->ii_NumIndexKeyAttrs == 1 &&
                                                   indexInfo->ii_IndexAttrNumbers[0] == a_carrier);
                        const lp_tier0_record *t0 = is_atom_hilbert_pred ? lp_pg_tier0() : NULL;
                        if (indexInfo->ii_Predicate != NIL && indexInfo->ii_PredicateState == NULL)
                            indexInfo->ii_PredicateState = ExecPrepareQual(indexInfo->ii_Predicate, estate);
                        IndexUniqueCheck checkUnique = indexInfo->ii_Unique
                            ? (indexRel->rd_index->indimmediate ? UNIQUE_CHECK_YES : UNIQUE_CHECK_PARTIAL)
                            : UNIQUE_CHECK_NO;

                        bool direct_simple = (indexInfo->ii_Predicate == NIL &&
                                              indexInfo->ii_Expressions == NIL &&
                                              indexInfo->ii_NumIndexAttrs <= INDEX_MAX_KEYS);
                        if (direct_simple) {
                            for (int a = 0; a < indexInfo->ii_NumIndexAttrs; a++) {
                                AttrNumber att = indexInfo->ii_IndexAttrNumbers[a];
                                if (att != a_id && att != a_tier && att != a_carrier &&
                                    att != a_hilb && att != a_mask) {
                                    direct_simple = false;
                                    break;
                                }
                            }
                        }

                        if (direct_simple) {
                            Datum values[INDEX_MAX_KEYS];
                            bool isnull[INDEX_MAX_KEYS];
                            int natts_idx = indexInfo->ii_NumIndexAttrs;
                            memset(isnull, 0, (size_t)natts_idx * sizeof(bool));
                            for (size_t k = 0; k < npart; k++) {
                                CHECK_FOR_INTERRUPTS();
                                const MergeRow *r = pass[k];
                                if (is_entity_mask_gin && r->mask.w[0] == 0) continue;
                                for (int a = 0; a < natts_idx; a++) {
                                    AttrNumber att = indexInfo->ii_IndexAttrNumbers[a];
                                    if (att == a_id) values[a] = PointerGetDatum(&r->id);
                                    else if (att == a_carrier) values[a] = r->carrier;
                                    else if (att == a_mask) values[a] = is_paths ? PointerGetDatum(&r->mask) : lp_pg_entity_mask_sql(r->mask.w[0]);
                                    else if (!is_paths && att == a_hilb) values[a] = Int64GetDatum(r->hilbert);
                                    else values[a] = Int16GetDatum(r->tier);
                                }
                                ItemPointerData tid_copy = r->tid;
                                index_insert(indexRel, values, isnull, &tid_copy, part, checkUnique, false, indexInfo);
                            }
                        } else {
                            for (size_t k = 0; k < npart; k++) {
                                CHECK_FOR_INTERRUPTS();
                                const MergeRow *r = pass[k];
                                if (is_entity_mask_gin && r->mask.w[0] == 0) continue;
                                if (is_atom_hilbert_pred && t0 && !lp_tier0_contains(t0, &r->id)) continue;
                                if (is_file_phys_pred && !(r->mask.w[0] & (UINT64_C(1) << LP_KIND_FILE))) continue;
                                if (is_claim_pred) {
                                    if (!(r->mask.w[0] & (UINT64_C(1) << LP_KIND_CLAIM))) continue;
                                    ScopedGeo path = geo_of(r->carrier);
                                    if (!geo_has_predicate(path.p)) continue;
                                }
                                if (is_roles_phys_pred &&
                                    !lp_pg_path_has_roles(r->carrier, (uint8)((1u << LP_SAID_CLAIM) | (1u << LP_SAID_RECORD))))
                                    continue;
                                ExecClearTuple(s);
                                memset(s->tts_isnull, 0, (size_t)natts * sizeof(bool));
                                s->tts_values[a_id - 1] = PointerGetDatum(&r->id);
                                if (a_tier != InvalidAttrNumber) s->tts_values[a_tier - 1] = Int16GetDatum(r->tier);
                                s->tts_values[a_carrier - 1] = r->carrier;
                                if (!is_paths) s->tts_values[a_hilb - 1] = Int64GetDatum(r->hilbert);
                                s->tts_values[a_mask - 1] = is_paths ? PointerGetDatum(&r->mask) : lp_pg_entity_mask_sql(r->mask.w[0]);
                                s->tts_tid = r->tid;
                                ExecStoreVirtualTuple(s);
                                ResetExprContext(econtext);
                                econtext->ecxt_scantuple = s;
                                if (indexInfo->ii_Predicate != NIL && !ExecQual(indexInfo->ii_PredicateState, econtext)) {
                                    ExecClearTuple(s);
                                    continue;
                                }
                                Datum values[INDEX_MAX_KEYS];
                                bool isnull[INDEX_MAX_KEYS];
                                FormIndexDatum(indexInfo, s, estate, values, isnull);
                                ItemPointerData tid_copy = r->tid;
                                index_insert(indexRel, values, isnull, &tid_copy, part, checkUnique, false, indexInfo);
                                ExecClearTuple(s);
                            }
                        }
                        if (timing) {
                            INSTR_TIME_SET_CURRENT(ti1);
                            INSTR_TIME_SUBTRACT(ti1, ti0);
                            double ms = INSTR_TIME_GET_MILLISEC(ti1);
                            if (RelationGetRelid(indexRel) == pkOid) timing->pk_ms += ms;
                            else if (indexRel->rd_rel->relam == GIN_AM_OID) timing->gin_ms += ms;
                            else if (indexRel->rd_rel->relam == GIST_AM_OID) timing->gist_ms += ms;
                            else timing->btree_ms += ms;
                        }
                    }
                    pfree(idx_order);
                    if (id_ord) pfree(id_ord);
                    pfree(ord);
                }
            } PG_FINALLY(); {
                for (int k = 0; k < nslots; k++) ExecDropSingleTupleTableSlot(slots[k]);
                pfree(slots);
                FreeBulkInsertState(bistate);
                ExecCloseIndices(rri);
                FreeExecutorState(estate);
                list_free(arbiter);
                table_close(part, NoLock);
            } PG_END_TRY();
        } else {
            TupleTableSlot *slot = table_slot_create(part, NULL);

            PG_TRY(); {
                for (size_t i = begin; i < end; i++) {
                    CHECK_FOR_INTERRUPTS();
                    MergeRow *r = &ins.v[i];
                    ExecClearTuple(slot);
                    memset(slot->tts_isnull, 0, (size_t)RelationGetDescr(part)->natts * sizeof(bool));
                    slot->tts_values[a_id - 1] = PointerGetDatum(&r->id);
                    if (a_tier != InvalidAttrNumber) slot->tts_values[a_tier - 1] = Int16GetDatum(r->tier);
                    slot->tts_values[a_carrier - 1] = r->carrier;
                    if (!is_paths) slot->tts_values[a_hilb - 1] = Int64GetDatum(r->hilbert);
                    slot->tts_values[a_mask - 1] = is_paths ? PointerGetDatum(&r->mask) : lp_pg_entity_mask_sql(r->mask.w[0]);
                    ExecStoreVirtualTuple(slot);

                    ItemPointerData conflictTid;
                    for (;;) {
                        if (!ExecCheckIndexConstraints(rri, slot, estate, &conflictTid, NULL, arbiter)) {
                            if (IsolationUsesXactSnapshot())
                                ereport(ERROR, (errcode(ERRCODE_UNIQUE_VIOLATION),
                                                errmsg("duplicate key value violates unique constraint")));
                            lp_push(concurrent_landed, *r);
                            break;
                        }
                        uint32 specToken = SpeculativeInsertionLockAcquire(GetTopTransactionId());
                        table_tuple_insert_speculative(part, slot, cid, 0, bistate, specToken);
                        bool specConflict = false;
                        List *recheck = ExecInsertIndexTuples(rri, slot, estate, false, true, &specConflict, arbiter, false);
                        list_free(recheck);
                        if (specConflict) {
                            table_tuple_complete_speculative(part, slot, specToken, false);
                            SpeculativeInsertionLockRelease(GetTopTransactionId());
                        } else {
                            table_tuple_complete_speculative(part, slot, specToken, true);
                            SpeculativeInsertionLockRelease(GetTopTransactionId());
                            inserted++;
                            part_inserted = true;
                            break;
                        }
                    }
                    ExecClearTuple(slot);
                }
                if (part_inserted) table_finish_bulk_insert(part, 0);
            } PG_FINALLY(); {
                FreeBulkInsertState(bistate);
                ExecDropSingleTupleTableSlot(slot);
                ExecCloseIndices(rri);
                FreeExecutorState(estate);
                list_free(arbiter);
                table_close(part, NoLock);
            } PG_END_TRY();
        }
        if (part_inserted && touched_parts) hash_search(touched_parts, &partOid, HASH_ENTER, NULL);
        begin = end;
    }
    lp_vec_free(&ins);
    return inserted;
}

static uint64 merge_enrich_subset(Relation parent, bool is_paths, Oid idtype, int nparts, const Oid *parts, const Oid *pks,
                                  const MergeRow *rows, size_t n, Snapshot snap, HTAB *touched_parts)
{
    if (!n) return 0;
    PartitionKey pkey = RelationGetPartitionKey(parent);
    PartitionDesc pdesc = pkey ? RelationGetPartitionDesc(parent, true) : NULL;
    Oid parent_oid = RelationGetRelid(parent);
    bool by_tier = lp_pg_enr_canonical_is_by_tier(parent_oid, pkey);
    StageEnrichRow *er = palloc(sizeof(StageEnrichRow) * n);
    for (size_t i = 0; i < n; i++) {
        er[i] = (StageEnrichRow){
            .id = rows[i].id,
            .partition = lp_pg_enr_route_canonical_partition(parent_oid, pkey, pdesc, &rows[i].id, rows[i].tier),
            .tier = rows[i].tier, .mask = rows[i].mask,
            .carrier_null = rows[i].carrier_null, .hilbert_null = rows[i].hilbert_null,
            .carrier = rows[i].carrier, .hilbert = rows[i].hilbert
        };
    }
    lp_sort(er, n, sizeof(*er), lp_pg_enr_stage_enrich_cmp);
    uint64 updated = 0;
    for (size_t begin = 0; begin < n;) {
        size_t end = begin + 1;
        while (end < n && er[end].partition == er[begin].partition) end++;
        Oid partOid = er[begin].partition;
        Relation part = table_open(partOid, RowExclusiveLock);
        Oid pkOid = lp_pg_enr_find_partition_pk(nparts, parts, pks, part, partOid);
        table_close(part, NoLock);
        bool touched = false;
        size_t part_matched = 0;
        updated += lp_pg_enr_enrich_partition_rows(partOid, pkOid, idtype, is_paths, true, true,
                                                   parent_oid, er + begin, end - begin, snap, &touched, &part_matched);
        if (by_tier && part_matched < (end - begin)) {
            size_t sn = end - begin;
            lp_id *sids = palloc(sn * sizeof(lp_id));
            int16 *actual_tiers = palloc(sn * sizeof(int16));
            for (size_t k = 0; k < sn; k++) sids[k] = er[begin + k].id;
            lp_pg_lookup_entity_tiers(sids, sn, actual_tiers);
            for (size_t k = 0; k < sn; k++) {
                if (actual_tiers[k] >= 0 &&
                    lp_pg_enr_route_canonical_partition(parent_oid, pkey, pdesc, &sids[k], actual_tiers[k]) != partOid) {
                    pfree(actual_tiers);
                    pfree(sids);
                    pfree(er);
                    ereport(ERROR, (errcode(ERRCODE_CHECK_VIOLATION),
                                    errmsg("laplace_merge_stage: conflicting entity tier")));
                }
            }
            pfree(actual_tiers);
            pfree(sids);
        }
        if (touched && touched_parts) hash_search(touched_parts, &partOid, HASH_ENTER, NULL);
        begin = end;
    }
    pfree(er);
    return updated;
}

static void merge_probe_present(MergeRow *erows, MergeRow *prows, size_t n, size_t np, bool latest_snap)
{
    bool pushed_snap = false;
    if (latest_snap) {
        PushActiveSnapshot(GetLatestSnapshot());
        pushed_snap = true;
    }
    lp_id *probe_ids = palloc(np * sizeof(lp_id));
    int16 *probe_tiers = palloc(np * sizeof(int16));
    size_t *probe_idx = palloc(np * sizeof(size_t));
    bool *probe_res = palloc0(np * sizeof(bool));
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        if (!erows[i].present || !prows[i].present) {
            probe_ids[k] = erows[i].id;
            probe_tiers[k] = erows[i].tier;
            probe_idx[k++] = i;
        }
    }
    PG_TRY(); {
        lp_pg_present_tiers(probe_ids, probe_tiers, k, probe_res);
        for (size_t j = 0; j < k; j++)
            if (probe_res[j]) {
                size_t idx = probe_idx[j];
                erows[idx].present = true;
                prows[idx].present = true;
            }
    } PG_FINALLY(); {
        if (pushed_snap) PopActiveSnapshot();
        pfree(probe_ids); pfree(probe_tiers); pfree(probe_idx); pfree(probe_res);
    } PG_END_TRY();
}

static void merge_collect_existing(const MergeRowVec *erows, const MergeRowVec *prows,
                                   bool has_ent_tier, const bool *phys_verified,
                                   MergeRowVec *e_exist, MergeRowVec *p_exist)
{
    e_exist->n = 0;
    p_exist->n = 0;
    for (size_t i = 0; i < erows->n; i++) {
        if (!erows->v[i].present) continue;
        /* On tier-free entity(id PK), an existing row carrying neither carrier/hilbert
         * checks nor nonzero entity mask bits is a mathematical no-op: avoid millions
         * of redundant PK probes and random heap fetches on retries/overlapping corpora. */
        if (!has_ent_tier && erows->v[i].carrier_null && erows->v[i].hilbert_null && erows->v[i].mask.w[0] == 0)
            continue;
        lp_push(e_exist, erows->v[i]);
    }
    for (size_t i = 0; i < prows->n; i++) {
        if (!prows->v[i].present) continue;
        /* An index-verified (entity, tier) physicality row with null carrier and
         * zero mask bits is a mathematical no-op: skip random heap enrichment reads. */
        if (phys_verified && phys_verified[i] && prows->v[i].carrier_null &&
            (prows->v[i].mask.w[0] | prows->v[i].mask.w[1] | prows->v[i].mask.w[2] | prows->v[i].mask.w[3]) == 0)
            continue;
        lp_push(p_exist, prows->v[i]);
    }
}

static ArrayType *merge_records(Relation stage_e, Relation stage_p, bool defer_index,
                                bytea *entities, bytea *paths, LpBatchResult *result)
{
    bool batch = entities != NULL;
    Oid ent_oid = lp_pg_relation("entity"), path_oid = lp_pg_relation("physicality");
    Relation ent_parent = table_open(ent_oid, AccessShareLock);
    Relation path_parent = table_open(path_oid, AccessShareLock);
    bool has_ent_tier = (get_attnum(ent_oid, "tier") != InvalidAttrNumber);
    const char *e_req_sel_t[] = {"id", "tier", "mask", "coord", "hilbert"};
    const char *e_req_sel_nt[] = {"id", "mask", "coord", "hilbert"};
    const char *p_req_sel[] = {"entity", "tier", "mask", "path"};
    lp_pg_enr_require_table_or_col_acl(ent_oid, ACL_SELECT, has_ent_tier ? e_req_sel_t : e_req_sel_nt, has_ent_tier ? 5 : 4);
    lp_pg_enr_require_table_or_col_acl(ent_oid, ACL_INSERT, has_ent_tier ? e_req_sel_t : e_req_sel_nt, has_ent_tier ? 5 : 4);
    lp_pg_enr_require_table_or_col_acl(ent_oid, ACL_UPDATE, has_ent_tier ? (const char *[]){"tier", "mask"} : (const char *[]){"mask"}, has_ent_tier ? 2 : 1);
    lp_pg_enr_require_table_or_col_acl(path_oid, ACL_SELECT, p_req_sel, 4);
    lp_pg_enr_require_table_or_col_acl(path_oid, ACL_INSERT, p_req_sel, 4);
    lp_pg_enr_require_table_or_col_acl(path_oid, ACL_UPDATE, (const char *[]){"tier", "mask", "path"}, 3);

    MemoryContext merge_ctx = AllocSetContextCreate(CurrentMemoryContext, "Native merge payload", ALLOCSET_DEFAULT_SIZES);
    MergeRowVec erows = {0}, prows = {0};
    MergeRowVec e_conc = {0}, p_conc = {0};
    MergeRowVec e_exist = {0}, p_exist = {0};
    instr_time t0, t1, t2, t5;
    INSTR_TIME_SET_CURRENT(t0);
    bool use_pres = stage_load_and_validate(stage_e, stage_p, entities, paths, ent_oid, path_oid, merge_ctx, &erows, &prows);
    INSTR_TIME_SET_CURRENT(t1);

    /* Close stage relations before truncate while keeping AccessExclusiveLock to EOT. */
    if (!batch) { table_close(stage_e, NoLock); table_close(stage_p, NoLock); }

    Oid e_idtype = get_atttype(ent_oid, get_attnum(ent_oid, "id"));
    Oid p_idtype = get_atttype(path_oid, get_attnum(path_oid, "entity"));
    const Oid *eparts = NULL, *epks = NULL, *pparts = NULL, *ppks = NULL;
    int neparts = lp_pg_canonical_partitions("entity", &eparts, &epks, NULL, NULL);
    int npparts = lp_pg_canonical_partitions("physicality", &pparts, &ppks, NULL, NULL);

    /* Try non-blocking per-prefix advisory locks before presence probing.
     * Parallel ingest lanes own disjoint id.b[0] prefixes and succeed without
     * contention, enabling batched table_multi_insert without speculative
     * double-pinning. Overlapping concurrent writers fall back immediately to
     * speculative insertion and preserve Lock|transactionid waiting semantics. */
    volatile bool exclusive_buckets = !IsolationUsesXactSnapshot();
    size_t n = erows.n;
    size_t np = 0, nnoop = 0;
    for (size_t i = 0; i < n; i++) {
        if (!erows.v[i].present || !prows.v[i].present) np++;
        else if (prows.v[i].carrier_null &&
                 (prows.v[i].mask.w[0] | prows.v[i].mask.w[1] | prows.v[i].mask.w[2] | prows.v[i].mask.w[3]) == 0)
            nnoop++;
    }
    if (!batch && n > 0 && exclusive_buckets && np > 0) {
        uint8_t b0_seen[256] = {0};
        for (size_t i = 0; i < n; i++)
            if (!erows.v[i].present || !prows.v[i].present)
                b0_seen[erows.v[i].id.b[0]] = 1;
        for (int b = 0; b < 256; b++) {
            if (!b0_seen[b]) continue;
            if (!DatumGetBool(DirectFunctionCall2(pg_try_advisory_xact_lock_int4,
                                                  Int32GetDatum(1279348804), Int32GetDatum(b)))) {
                exclusive_buckets = false;
                ereport(LOG, (errmsg("laplace_merge_stage: bucket 0x%02x advisory lock contended; falling back to speculative row insert (%zu rows)",
                                     b, n)));
                break;
            }
        }
    }

    /* When we hold advisory bucket locks, attempt direct fast_multi insertion
     * inside a subtransaction. If the caller already pruned novel IDs (use_pres),
     * also skip the upfront lp_pg_present_tiers scan over entity_pkey. Because
     * another concurrent lane may have fallen back to speculative insertion on an
     * overlapping bucket without acquiring that bucket's advisory lock, any
     * ERRCODE_UNIQUE_VIOLATION or ERRCODE_T_R_DEADLOCK_DETECTED rolls back the
     * write subtransaction cleanly (releasing all row/index locks and unblocking
     * peers), drops exclusive_buckets to false, re-probes GetLatestSnapshot(),
     * and retries with strict entity-before-physicality speculative insertion. */
    volatile bool try_optimistic = (!batch && n > 0 && exclusive_buckets && np > 0);
    bool skip_upfront_probe = (try_optimistic && use_pres);
    uint8 *init_present = (n > 0) ? palloc(n * sizeof(uint8)) : NULL;
    for (size_t i = 0; i < n; i++)
        init_present[i] = (uint8)((erows.v[i].present ? 1u : 0u) | (prows.v[i].present ? 2u : 0u));
    bool *phys_verified = (nnoop > 0) ? palloc0(n * sizeof(bool)) : NULL;
    if (nnoop > 0 && batch) {
        /* validate_batch_children already checked the exact physicality
         * keys of every claimed hit under this same withdrawal lock. */
        for (size_t i = 0; i < n; i++) phys_verified[i] = prows.v[i].present;
    } else if (nnoop > 0) {
        lp_id *pnoop_ids = palloc(nnoop * sizeof(lp_id));
        int16 *pnoop_tiers = palloc(nnoop * sizeof(int16));
        size_t *pnoop_idx = palloc(nnoop * sizeof(size_t));
        bool *pnoop_res = palloc0(nnoop * sizeof(bool));
        size_t k = 0;
        for (size_t i = 0; i < n; i++) {
            if (erows.v[i].present && prows.v[i].present && prows.v[i].carrier_null &&
                (prows.v[i].mask.w[0] | prows.v[i].mask.w[1] | prows.v[i].mask.w[2] | prows.v[i].mask.w[3]) == 0) {
                pnoop_ids[k] = prows.v[i].id;
                pnoop_tiers[k] = prows.v[i].tier;
                pnoop_idx[k++] = i;
            }
        }
        lp_pg_present_physicality(pnoop_ids, pnoop_tiers, k, pnoop_res);
        for (size_t j = 0; j < k; j++)
            if (pnoop_res[j]) phys_verified[pnoop_idx[j]] = true;
        pfree(pnoop_ids); pfree(pnoop_tiers); pfree(pnoop_idx); pfree(pnoop_res);
    }

    if (n > 0 && np > 0 && !skip_upfront_probe)
        merge_probe_present(erows.v, prows.v, n, np, exclusive_buckets);

    merge_collect_existing(&erows, &prows, has_ent_tier, phys_verified, &e_exist, &p_exist);

    HASHCTL hctl = {.keysize = sizeof(Oid), .entrysize = sizeof(Oid)};
    HTAB *touched_parts = hash_create("Merge touched physicality partitions", Max(npparts, 1), &hctl, HASH_ELEM | HASH_BLOBS);

    INSTR_TIME_SET_CURRENT(t2);
    t5 = t2;

    MergePhaseTiming ent_tm = {0}, phy_tm = {0};
    volatile uint64 updated_rows = 0, entity_rows = 0, physicality_rows = 0;
    volatile bool optimistic_done = false;
    volatile double enrich_ms = 0.0, ent_ms = 0.0, phy_ms = 0.0;

    if (n > 0) {
        volatile int attempt = 0;
        for (;;) {
            CHECK_FOR_INTERRUPTS();
            volatile bool attempt_opt = (attempt == 0 && try_optimistic);
            bool attempt_fast = attempt_opt || exclusive_buckets;
            e_conc.n = 0;
            p_conc.n = 0;
            memset(&ent_tm, 0, sizeof(ent_tm));
            memset(&phy_tm, 0, sizeof(phy_tm));

            MemoryContext oldcontext = CurrentMemoryContext;
            ResourceOwner oldowner = CurrentResourceOwner;
            HTAB *volatile attempt_touched = hash_create("Merge attempt touched parts", Max(npparts, 1), &hctl, HASH_ELEM | HASH_BLOBS);
            HTAB *attempt_ent_touched = batch ? attempt_touched : NULL;

            BeginInternalSubTransaction(NULL);
            MemoryContextSwitchTo(oldcontext);
            volatile bool succeeded = false;
            PG_TRY(); {
                bool pushed_snap = false;
                if (attempt > 0) {
                    PushActiveSnapshot(GetLatestSnapshot());
                    pushed_snap = true;
                }
                Snapshot esnap = GetActiveSnapshot();
                instr_time p0, p1;
                double a_enr_ms = 0.0, a_ent_ms = 0.0, a_phy_ms = 0.0;

                /* Strict table order: finish all entity enrichment and insertion
                 * before touching physicality so concurrent writers never invert
                 * entity <-> physicality lock order. */
                INSTR_TIME_SET_CURRENT(p0);
                uint64 u = merge_enrich_subset(ent_parent, false, e_idtype, neparts, eparts, epks,
                                               e_exist.v, e_exist.n, esnap, attempt_ent_touched);
                INSTR_TIME_SET_CURRENT(p1);
                INSTR_TIME_SUBTRACT(p1, p0);
                a_enr_ms += INSTR_TIME_GET_MILLISEC(p1);

                INSTR_TIME_SET_CURRENT(p0);
                uint64 er = merge_insert_table(ent_parent, "entity", false, e_idtype, neparts, eparts, epks,
                                               erows.v, erows.n, &e_conc, attempt_ent_touched, attempt_fast, &ent_tm);
                INSTR_TIME_SET_CURRENT(p1);
                INSTR_TIME_SUBTRACT(p1, p0);
                a_ent_ms += INSTR_TIME_GET_MILLISEC(p1);

                if (e_conc.n > 0) {
                    INSTR_TIME_SET_CURRENT(p0);
                    Snapshot latest = RegisterSnapshot(GetLatestSnapshot());
                    PG_TRY(); {
                        u += merge_enrich_subset(ent_parent, false, e_idtype, neparts, eparts, epks,
                                                 e_conc.v, e_conc.n, latest, attempt_ent_touched);
                    } PG_FINALLY(); {
                        UnregisterSnapshot(latest);
                    } PG_END_TRY();
                    INSTR_TIME_SET_CURRENT(p1);
                    INSTR_TIME_SUBTRACT(p1, p0);
                    a_enr_ms += INSTR_TIME_GET_MILLISEC(p1);
                }

                INSTR_TIME_SET_CURRENT(p0);
                u += merge_enrich_subset(path_parent, true, p_idtype, npparts, pparts, ppks,
                                         p_exist.v, p_exist.n, esnap, attempt_touched);
                INSTR_TIME_SET_CURRENT(p1);
                INSTR_TIME_SUBTRACT(p1, p0);
                a_enr_ms += INSTR_TIME_GET_MILLISEC(p1);

                INSTR_TIME_SET_CURRENT(p0);
                uint64 pr = merge_insert_table(path_parent, "physicality", true, p_idtype, npparts, pparts, ppks,
                                               prows.v, prows.n, &p_conc, attempt_touched, attempt_fast, &phy_tm);
                INSTR_TIME_SET_CURRENT(p1);
                INSTR_TIME_SUBTRACT(p1, p0);
                a_phy_ms += INSTR_TIME_GET_MILLISEC(p1);

                if (p_conc.n > 0) {
                    INSTR_TIME_SET_CURRENT(p0);
                    Snapshot latest = RegisterSnapshot(GetLatestSnapshot());
                    PG_TRY(); {
                        u += merge_enrich_subset(path_parent, true, p_idtype, npparts, pparts, ppks,
                                                 p_conc.v, p_conc.n, latest, attempt_touched);
                    } PG_FINALLY(); {
                        UnregisterSnapshot(latest);
                    } PG_END_TRY();
                    INSTR_TIME_SET_CURRENT(p1);
                    INSTR_TIME_SUBTRACT(p1, p0);
                    a_enr_ms += INSTR_TIME_GET_MILLISEC(p1);
                }

                if (pushed_snap) PopActiveSnapshot();
                if (er != pr)
                    ereport(ERROR, (errcode(ERRCODE_DATA_CORRUPTED),
                                    errmsg("laplace_merge_stage: unpaired entity/physicality insert count (%llu != %llu)",
                                           (unsigned long long)er, (unsigned long long)pr)));

                ReleaseCurrentSubTransaction();
                MemoryContextSwitchTo(oldcontext);
                CurrentResourceOwner = oldowner;

                HASH_SEQ_STATUS aseq;
                hash_seq_init(&aseq, attempt_touched);
                Oid *apo;
                while ((apo = hash_seq_search(&aseq))) hash_search(touched_parts, apo, HASH_ENTER, NULL);
                hash_destroy(attempt_touched);

                updated_rows = u;
                entity_rows = er;
                physicality_rows = pr;
                optimistic_done = attempt_opt;
                enrich_ms = a_enr_ms;
                ent_ms = a_ent_ms;
                phy_ms = a_phy_ms;
                succeeded = true;
            } PG_CATCH(); {
                MemoryContextSwitchTo(oldcontext);
                ErrorData *edata = CopyErrorData();
                FlushErrorState();
                RollbackAndReleaseCurrentSubTransaction();
                MemoryContextSwitchTo(oldcontext);
                CurrentResourceOwner = oldowner;
                hash_destroy(attempt_touched);

                bool is_opt_retry = (attempt_opt &&
                                     (edata->sqlerrcode == ERRCODE_UNIQUE_VIOLATION ||
                                      edata->sqlerrcode == ERRCODE_T_R_DEADLOCK_DETECTED));
                bool is_deadlock_retry = (!IsolationUsesXactSnapshot() &&
                                          edata->sqlerrcode == ERRCODE_T_R_DEADLOCK_DETECTED &&
                                          attempt < MERGE_MAX_DEADLOCK_RETRIES);
                if (!is_opt_retry && !is_deadlock_retry) {
                    lp_vec_free(&erows); lp_vec_free(&prows);
                    lp_vec_free(&e_exist); lp_vec_free(&p_exist);
                    lp_vec_free(&e_conc); lp_vec_free(&p_conc);
                    ReThrowError(edata);
                }
                if (edata->sqlerrcode == ERRCODE_T_R_DEADLOCK_DETECTED)
                    ereport(LOG, (errmsg("laplace_merge_stage: deadlock retry %d/%d (%zu rows, opt=%d)",
                                         attempt + 1, MERGE_MAX_DEADLOCK_RETRIES, n, (int)attempt_opt)));
                FreeErrorData(edata);

                /* Force speculative (partition, id)-ordered insertion on retry
                 * and re-classify novel rows against GetLatestSnapshot(). */
                exclusive_buckets = false;
                if (!attempt_opt)
                    pg_usleep((long)(1000 * (attempt + 1)));

                size_t retry_np = 0;
                for (size_t i = 0; i < n; i++) {
                    erows.v[i].present = (init_present[i] & 1u) != 0;
                    prows.v[i].present = (init_present[i] & 2u) != 0;
                    if (!erows.v[i].present || !prows.v[i].present) retry_np++;
                }
                if (retry_np > 0)
                    merge_probe_present(erows.v, prows.v, n, retry_np, true);

                merge_collect_existing(&erows, &prows, has_ent_tier, phys_verified, &e_exist, &p_exist);
                attempt++;
            } PG_END_TRY();
            if (succeeded) break;
        }
    }
    INSTR_TIME_SET_CURRENT(t5);
    if (phys_verified) pfree(phys_verified);
    if (init_present) pfree(init_present);
    {
        instr_time d_tot = t5;
        INSTR_TIME_SUBTRACT(d_tot, t0);
        double tot_ms = INSTR_TIME_GET_MILLISEC(d_tot);
        if (message_level_is_interesting(DEBUG1) || tot_ms >= 500.0) {
            instr_time d_stage = t1, d_probe = t2;
            INSTR_TIME_SUBTRACT(d_stage, t0);
            INSTR_TIME_SUBTRACT(d_probe, t1);
            ereport(tot_ms >= 500.0 ? LOG : DEBUG1,
                    (errmsg("laplace_merge_stage(%zu rows, %llu ins, fast=%d, opt=%d): total=%.1fms stage=%.1fms probe=%.1fms enrich=%.1fms entity=%.1fms(h=%.1f pk=%.1f bt=%.1f gi=%.1f gn=%.1f) phys=%.1fms(h=%.1f pk=%.1f gn=%.1f)",
                            erows.n, (unsigned long long)entity_rows, (int)exclusive_buckets, (int)optimistic_done, tot_ms,
                            INSTR_TIME_GET_MILLISEC(d_stage), INSTR_TIME_GET_MILLISEC(d_probe),
                            enrich_ms, ent_ms,
                            ent_tm.heap_ms, ent_tm.pk_ms, ent_tm.btree_ms, ent_tm.gist_ms, ent_tm.gin_ms,
                            phy_ms,
                            phy_tm.heap_ms, phy_tm.pk_ms, phy_tm.gin_ms)));
        }
    }

    int ntouched = hash_get_num_entries(touched_parts);
    Oid *pending_oids = palloc((Size)Max(ntouched, 1) * sizeof(Oid));
    int pi = 0;
    HASH_SEQ_STATUS hseq;
    hash_seq_init(&hseq, touched_parts);
    Oid *po;
    while ((po = hash_seq_search(&hseq))) pending_oids[pi++] = *po;
    hash_destroy(touched_parts);
    if (pi > 1) lp_sort(pending_oids, (size_t)pi, sizeof(Oid), lp_pg_enr_oid_cmp);

    ArrayType *pending_arr = NULL;
    if (defer_index && pi > 0) {
        Datum *od = palloc((Size)pi * sizeof(Datum));
        for (int i = 0; i < pi; i++) od[i] = ObjectIdGetDatum(pending_oids[i]);
        pending_arr = construct_array(od, pi, OIDOID, sizeof(Oid), true, TYPALIGN_INT);
        pfree(od);
    } else {
        if (!defer_index && pi > 0) lp_pg_enr_clean_partition_oid_list(pending_oids, pi, batch);
        pending_arr = construct_empty_array(OIDOID);
    }
    pfree(pending_oids);

    table_close(ent_parent, NoLock);
    table_close(path_parent, NoLock);
    lp_vec_free(&erows); lp_vec_free(&prows);
    lp_vec_free(&e_exist); lp_vec_free(&p_exist);
    lp_vec_free(&e_conc); lp_vec_free(&p_conc);
    MemoryContextDelete(merge_ctx);

    CommandCounterIncrement();
    lp_pg_posting_delta((int64)physicality_rows);
    if (!physicality_rows && entity_rows) lp_pg_read_changed();
    result->entities = (int64)entity_rows;
    result->paths = (int64)physicality_rows;
    result->updated = (int64)updated_rows;
    return pending_arr;
}

void lp_batch_merge(bytea *entities, bytea *paths, LpBatchResult *result)
{
    merge_records(NULL, NULL, false, entities, paths, result);
}

PG_FUNCTION_INFO_V1(laplace_merge_stage);
Datum laplace_merge_stage(PG_FUNCTION_ARGS)
{
    bool has_defer = (PG_NARGS() >= 3);
    if (has_defer && PG_ARGISNULL(2))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_merge_stage requires an explicit index-maintenance policy")));
    bool defer_index = has_defer ? PG_GETARG_BOOL(2) : false;

    Oid e_oid = PG_GETARG_OID(0), p_oid = PG_GETARG_OID(1);
    Oid stage_ns = get_namespace_oid("stage", false);
    if (!OidIsValid(e_oid) || !OidIsValid(p_oid) || e_oid == p_oid ||
        get_rel_namespace(e_oid) != stage_ns || get_rel_namespace(p_oid) != stage_ns ||
        get_rel_persistence(e_oid) != RELPERSISTENCE_UNLOGGED || get_rel_persistence(p_oid) != RELPERSISTENCE_UNLOGGED ||
        get_rel_relkind(e_oid) != RELKIND_RELATION || get_rel_relkind(p_oid) != RELKIND_RELATION)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_merge_stage requires distinct UNLOGGED stage input tables")));

    /* Acquire AccessExclusiveLock upfront in deterministic OID order (including
     * TOAST relations) because lp_pg_truncate_rel truncates both stage tables at
     * the end of the call. Locking upfront avoids ShareLock->AccessExclusiveLock
     * upgrades and concurrent autovacuum updates on the stage TOAST tables. */
    Relation stage_e, stage_p;
    if (e_oid < p_oid) {
        stage_e = try_relation_open(e_oid, AccessExclusiveLock);
        stage_p = try_relation_open(p_oid, AccessExclusiveLock);
    } else {
        stage_p = try_relation_open(p_oid, AccessExclusiveLock);
        stage_e = try_relation_open(e_oid, AccessExclusiveLock);
    }
    if (!stage_e || !stage_p ||
        RelationGetNamespace(stage_e) != stage_ns || stage_e->rd_rel->relpersistence != RELPERSISTENCE_UNLOGGED || stage_e->rd_rel->relkind != RELKIND_RELATION ||
        RelationGetNamespace(stage_p) != stage_ns || stage_p->rd_rel->relpersistence != RELPERSISTENCE_UNLOGGED || stage_p->rd_rel->relkind != RELKIND_RELATION) {
        if (stage_e) table_close(stage_e, NoLock);
        if (stage_p) table_close(stage_p, NoLock);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_merge_stage requires distinct UNLOGGED stage input tables")));
    }
    if (OidIsValid(stage_e->rd_rel->reltoastrelid))
        LockRelationOid(stage_e->rd_rel->reltoastrelid, AccessExclusiveLock);
    if (OidIsValid(stage_p->rd_rel->reltoastrelid))
        LockRelationOid(stage_p->rd_rel->reltoastrelid, AccessExclusiveLock);

    LpBatchResult result = {0};
    ArrayType *pending_arr = merge_records(stage_e, stage_p, defer_index, NULL, NULL, &result);
    lp_pg_truncate_rel(e_oid, p_oid);

    TupleDesc desc;
    if (get_call_result_type(fcinfo, NULL, &desc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR, (errmsg("laplace_merge_stage requires composite result")));
    Datum vals[4] = {
        Int64GetDatum(result.entities),
        Int64GetDatum(result.paths),
        Int64GetDatum(result.updated),
        pending_arr ? PointerGetDatum(pending_arr) : (Datum)0
    };
    bool nulls[4] = {false, false, false, pending_arr == NULL};
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(BlessTupleDesc(desc), vals, nulls)));
}
