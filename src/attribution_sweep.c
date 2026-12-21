/* Zero-SPI orphan DAG sweep and surgical witness un-merge kernels
 * (laplace_sweep_orphans, laplace_forget_witnesses). */
#include "attribution_internal.h"

typedef struct {
    lp_id id;
    Oid partition;
} PartIdItem;

static int part_id_item_cmp(const void *a, const void *b)
{
    const PartIdItem *x = a, *y = b;
    int c = (x->partition > y->partition) - (x->partition < y->partition);
    return c ? c : lp_id_cmp(&x->id, &y->id);
}

static int64 delete_part_matching_ids(Oid partOid, Oid pkOid, const char *relname, Oid native_id,
                                      const PartIdItem *items, size_t begin, size_t end, size_t array_ids)
{
    PgRelWriter w;
    lp_pg_attr_writer_open(&w, partOid, false);
    if (!OidIsValid(pkOid)) pkOid = RelationGetPrimaryKeyIndex(w.rel, false);
    if (!OidIsValid(pkOid)) ereport(ERROR, (errmsg("Native %s: partition has no primary index", relname)));
    Relation idx = index_open(pkOid, AccessShareLock);
    Oid eq_op = get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
    RegProcedure eq_proc = get_opcode(eq_op);

    lp_vec(ItemPointerData) tids = {0};
    IndexScanDesc scan = index_beginscan(w.rel, idx, w.snap, NULL, 1, 0);
    for (size_t c0 = begin; c0 < end;) {
        CHECK_FOR_INTERRUPTS();
        size_t c1 = Min(end, c0 + array_ids);
        size_t len = c1 - c0;
        Datum *vals = palloc(sizeof(Datum) * len);
        for (size_t k = 0; k < len; k++) vals[k] = PointerGetDatum(&items[c0 + k].id);
        ArrayType *wanted = construct_array(vals, (int)len, native_id, sizeof(lp_id), false, TYPALIGN_CHAR);
        pfree(vals);

        ScanKeyData sk;
        ScanKeyEntryInitialize(&sk, SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                               idx->rd_indcollation[0], eq_proc, PointerGetDatum(wanted));
        index_rescan(scan, &sk, 1, NULL, 0);
        while (index_getnext_slot(scan, ForwardScanDirection, w.old_slot)) {
            CHECK_FOR_INTERRUPTS();
            lp_push(&tids, w.old_slot->tts_tid);
            ExecClearTuple(w.old_slot);
        }
        pfree(wanted);
        c0 = c1;
    }
    index_endscan(scan);
    index_close(idx, NoLock);

    int64 deleted = 0;
    for (size_t k = 0; k < tids.n; k++) {
        CHECK_FOR_INTERRUPTS();
        if (lp_pg_attr_writer_delete_tid(&w, &tids.v[k]))
            deleted++;
    }
    lp_vec_free(&tids);
    lp_pg_attr_writer_close(&w);
    return deleted;
}

static int64 delete_ids_from_partitioned_tiers(const char *relname, const char *col, Oid native_id,
                                               const lp_id *ids, const int16 *tiers, size_t n)
{
    (void)col;
    if (!n) return 0;

    Oid relid = lp_pg_relation(relname);
    Relation parent = table_open(relid, AccessShareLock);
    PartitionKey pkey = RelationGetPartitionKey(parent);
    AttrNumber tier_att = get_attnum(relid, "tier");
    bool by_tier = (pkey && pkey->strategy == PARTITION_STRATEGY_RANGE && pkey->partnatts == 1 &&
                    tier_att != InvalidAttrNumber && pkey->partattrs[0] == tier_att);
    PartitionDesc pdesc = (!by_tier && pkey) ? RelationGetPartitionDesc(parent, true) : NULL;

    const Oid *parts = NULL, *pks = NULL;
    const int16 *min_t = NULL, *max_t = NULL;
    int nparts = lp_pg_canonical_partitions(relname, &parts, &pks, NULL, NULL);
    if (by_tier && tiers) (void)lp_pg_canonical_tier_bounds(relname, &min_t, &max_t);
    bool route_by_tier = (by_tier && tiers && min_t && max_t);

    PartIdItem *items = palloc_extended(sizeof(*items) * n, MCXT_ALLOC_HUGE);
    size_t kept = 0;
    for (size_t i = 0; i < n; i++) {
        Oid part_oid = InvalidOid;
        if (route_by_tier) {
            int16 t = tiers[i];
            for (int p = 0; p < nparts; p++) {
                if (t >= min_t[p] && t <= max_t[p]) { part_oid = parts[p]; break; }
            }
            if (!OidIsValid(part_oid)) continue;
        } else if (!by_tier) {
            part_oid = lp_pg_enrichment_partition(relid, pkey, pdesc, PointerGetDatum(&ids[i]));
        }
        items[kept++] = (PartIdItem){ .id = ids[i], .partition = part_oid };
    }
    table_close(parent, NoLock);
    if (!kept) { pfree(items); return 0; }
    lp_sort(items, kept, sizeof(*items), part_id_item_cmp);

    size_t unique = 0;
    for (size_t i = 0; i < kept; i++) {
        if (!unique || items[unique - 1].partition != items[i].partition ||
            !lp_id_eq(&items[unique - 1].id, &items[i].id))
            items[unique++] = items[i];
    }

    size_t array_ids = (MaxAllocSize - ARR_OVERHEAD_NONULLS(1)) / sizeof(lp_id);
    int64 deleted = 0;

    if (by_tier && !route_by_tier) {
        for (int p = 0; p < nparts; p++) {
            CHECK_FOR_INTERRUPTS();
            deleted += delete_part_matching_ids(parts[p], pks[p], relname, native_id, items, 0, unique, array_ids);
        }
    } else {
        for (size_t begin = 0; begin < unique;) {
            CHECK_FOR_INTERRUPTS();
            size_t end = begin + 1;
            while (end < unique && items[end].partition == items[begin].partition) end++;
            Oid partOid = items[begin].partition;
            Oid pkOid = InvalidOid;
            for (int p = 0; p < nparts; p++) if (parts[p] == partOid) { pkOid = pks[p]; break; }
            deleted += delete_part_matching_ids(partOid, pkOid, relname, native_id, items, begin, end, array_ids);
            begin = end;
        }
    }

    pfree(items);
    return deleted;
}

int64 lp_pg_attr_delete_ids_from_partitioned(const char *relname, const char *col, Oid native_id,
                                             const lp_id *ids, size_t n)
{
    return delete_ids_from_partitioned_tiers(relname, col, native_id, ids, NULL, n);
}

typedef struct {
    const lp_id *chunk_ids;
    const size_t *chunk_idx;
    size_t n;
    bool *keep;
} SweepHolderCtx;

static void sweep_holder_visit(const PgHolderHit *hit, void *context)
{
    SweepHolderCtx *c = context;
    if (hit->ordinal < 1 || (size_t)hit->ordinal > c->n) return;
    size_t i = (size_t)(hit->ordinal - 1);
    if (hit->hub || !lp_id_eq(&hit->entity, &c->chunk_ids[i]))
        c->keep[c->chunk_idx[i]] = true;
}

static void sweep_collect_witness_ref(const lp_id *id, const lp_id *lineage, double trust, void *context)
{
    (void)trust;
    lp_idmap *refs = context;
    lp_idmap_put(refs, id, NULL);
    if (lineage) lp_idmap_put(refs, lineage, NULL);
}

typedef struct {
    lp_idmap *cand;
    uint32 *in_deg;
    lp_vec(uint32) edge_u;
    lp_vec(uint32) edge_v;
} SweepDagCtx;

static int cmp_u32(const void *a, const void *b)
{
    uint32 x = *(const uint32 *)a, y = *(const uint32 *)b;
    return (x > y) - (x < y);
}

static void sweep_dag_path_visit(const lp_id *id, Datum path, Datum mask, void *context)
{
    (void)mask;
    SweepDagCtx *c = context;
    int64 upos = lp_idmap_find(c->cand, id);
    if (upos < 0) return;
    bytea *ewkb = lp_pg_path_ewkb(path);
    int nv = 0;
    lp_id *keys = lp_pg_path_keys(ewkb, &nv);
    pfree(ewkb);
    if (nv <= 0 || !keys) return;
    lp_vec(uint32) uniq = {0};
    for (int i = 0; i < nv; i++) {
        if (lp_id_eq(id, &keys[i])) continue;
        int64 vpos = lp_idmap_find(c->cand, &keys[i]);
        if (vpos < 0 || vpos == upos) continue;
        lp_push(&uniq, (uint32)vpos);
    }
    pfree(keys);
    if (uniq.n > 1) lp_sort(uniq.v, uniq.n, sizeof(uint32), cmp_u32);
    for (size_t j = 0; j < uniq.n; j++) {
        if (j > 0 && uniq.v[j] == uniq.v[j - 1]) continue;
        lp_push(&c->edge_u, (uint32)upos);
        lp_push(&c->edge_v, uniq.v[j]);
        c->in_deg[uniq.v[j]]++;
    }
    lp_vec_free(&uniq);
}

static int64 sweep_orphan_map(lp_idmap *cand, Oid native_id)
{
    if (!cand || lp_idmap_count(cand) == 0) return 0;

    const Oid *path_parts = NULL;
    int n_path = lp_pg_canonical_partitions("physicality", &path_parts, NULL, NULL, NULL);

    /* attestation rows are immutable during sweep; read registered witnesses + lineages via partial index. */
    lp_idmap *attested_refs = lp_idmap_new();
    int64 deleted = 0;
    volatile bool snap_pushed = false;

    PushActiveSnapshot(GetTransactionSnapshot());
    snap_pushed = true;

    PG_TRY(); {
        lp_pg_scan_all_witnesses(sweep_collect_witness_ref, attested_refs);

        double total_paths = 0.0;
        for (int p = 0; p < n_path; p++) {
            Relation part = table_open(path_parts[p], AccessShareLock);
            if (part->rd_rel->reltuples > 0) total_paths += part->rd_rel->reltuples;
            table_close(part, NoLock);
        }

        size_t init_ncand = lp_idmap_count(cand);
        if (init_ncand <= 4000000 && (init_ncand <= 4096 || (double)init_ncand * 64.0 < total_paths)) {
            /* Top-down topological peel (Kahn): each candidate is probed at most once,
             * only after all its candidate parents are deleted. Any node with an
             * external holder stays alive and immediately prunes its entire subtree. */
            uint32 *in_deg = palloc_extended(init_ncand * sizeof(uint32), MCXT_ALLOC_HUGE | MCXT_ALLOC_ZERO);
            bool *attested = palloc_extended(init_ncand * sizeof(bool), MCXT_ALLOC_HUGE | MCXT_ALLOC_ZERO);
            int16 *cand_tier = palloc_extended(init_ncand * sizeof(int16), MCXT_ALLOC_HUGE);
            for (size_t i = 0; i < init_ncand; i++) {
                cand_tier[i] = -1;
                if (lp_idmap_find(attested_refs, lp_idmap_key(cand, i)) >= 0)
                    attested[i] = true;
            }
            lp_pg_lookup_entity_tiers(lp_idmap_keys(cand), init_ncand, cand_tier);

            SweepDagCtx dctx = { .cand = cand, .in_deg = in_deg };
            lp_pg_lookup_paths(lp_idmap_keys(cand), init_ncand, false, sweep_dag_path_visit, &dctx);

            size_t nedges = dctx.edge_u.n;
            size_t *child_off = palloc_extended((init_ncand + 1) * sizeof(size_t), MCXT_ALLOC_HUGE | MCXT_ALLOC_ZERO);
            for (size_t e = 0; e < nedges; e++) child_off[dctx.edge_u.v[e] + 1]++;
            for (size_t i = 0; i < init_ncand; i++) child_off[i + 1] += child_off[i];
            uint32 *child_dst = nedges ? palloc_extended(nedges * sizeof(uint32), MCXT_ALLOC_HUGE) : NULL;
            size_t *cursor = palloc_extended(init_ncand * sizeof(size_t), MCXT_ALLOC_HUGE);
            memcpy(cursor, child_off, init_ncand * sizeof(size_t));
            for (size_t e = 0; e < nedges; e++) {
                uint32 u = dctx.edge_u.v[e];
                child_dst[cursor[u]++] = dctx.edge_v.v[e];
            }
            pfree(cursor);
            lp_vec_free(&dctx.edge_u);
            lp_vec_free(&dctx.edge_v);

            lp_vec(uint32) frontier = {0};
            for (size_t i = 0; i < init_ncand; i++) {
                if (in_deg[i] == 0 && !attested[i]) lp_push(&frontier, (uint32)i);
            }

            while (frontier.n > 0) {
                CHECK_FOR_INTERRUPTS();
                size_t nf = frontier.n;
                bool *keep = palloc0(nf);
                bool *needs_fb = palloc0(nf);
                lp_id *probe_ids = palloc(nf * sizeof(lp_id));
                int16 *probe_tiers = palloc(nf * sizeof(int16));
                for (size_t i = 0; i < nf; i++) {
                    uint32 idx = frontier.v[i];
                    probe_ids[i] = *lp_idmap_key(cand, idx);
                    probe_tiers[i] = cand_tier[idx];
                }
                lp_pg_mark_holders_exist(probe_ids, probe_tiers, nf, keep, needs_fb);

                lp_vec(lp_id) fb_ids = {0};
                lp_vec(size_t) fb_idx = {0};
                for (size_t i = 0; i < nf; i++) {
                    if (!keep[i] && needs_fb[i]) {
                        lp_push(&fb_ids, probe_ids[i]);
                        lp_push(&fb_idx, i);
                    }
                }
                pfree(needs_fb);
                pfree(probe_ids);
                pfree(probe_tiers);

                for (size_t off = 0; off < fb_ids.n; off += 4096) {
                    CHECK_FOR_INTERRUPTS();
                    size_t chunk = Min((size_t)4096, fb_ids.n - off);
                    SweepHolderCtx hctx = {
                        .chunk_ids = fb_ids.v + off,
                        .chunk_idx = fb_idx.v + off,
                        .n = chunk,
                        .keep = keep
                    };
                    lp_pg_holders_direct(fb_ids.v + off, (int)chunk, NULL, 0,
                                         true, -1, 2, 3, 0, 0, sweep_holder_visit, &hctx);
                }
                lp_vec_free(&fb_ids);
                lp_vec_free(&fb_idx);

                lp_vec(lp_id) to_delete = {0};
                lp_vec(int16) del_tiers = {0};
                lp_vec(uint32) del_idx = {0};
                bool all_tiered = true;
                for (size_t i = 0; i < nf; i++) {
                    if (!keep[i]) {
                        uint32 idx = frontier.v[i];
                        lp_push(&to_delete, *lp_idmap_key(cand, idx));
                        lp_push(&del_tiers, cand_tier[idx]);
                        if (cand_tier[idx] < 0) all_tiered = false;
                        lp_push(&del_idx, idx);
                    }
                }
                pfree(keep);
                frontier.n = 0;

                if (!to_delete.n) {
                    lp_vec_free(&to_delete);
                    lp_vec_free(&del_tiers);
                    lp_vec_free(&del_idx);
                    break;
                }

                lp_pg_attr_delete_ids_from_partitioned("consensus", "claim", native_id, to_delete.v, to_delete.n);
                delete_ids_from_partitioned_tiers("physicality", "entity", native_id, to_delete.v,
                                                  all_tiered ? del_tiers.v : NULL, to_delete.n);
                deleted += delete_ids_from_partitioned_tiers("entity", "id", native_id, to_delete.v,
                                                             all_tiered ? del_tiers.v : NULL, to_delete.n);
                lp_vec_free(&to_delete);
                lp_vec_free(&del_tiers);

                for (size_t i = 0; i < del_idx.n; i++) {
                    uint32 u = del_idx.v[i];
                    for (size_t e = child_off[u]; e < child_off[u + 1]; e++) {
                        uint32 v = child_dst[e];
                        if (in_deg[v] > 0 && --in_deg[v] == 0 && !attested[v])
                            lp_push(&frontier, v);
                    }
                }
                lp_vec_free(&del_idx);

                CommandCounterIncrement();
                PopActiveSnapshot();
                snap_pushed = false;
                PushActiveSnapshot(GetTransactionSnapshot());
                snap_pushed = true;
            }

            lp_vec_free(&frontier);
            if (child_dst) pfree(child_dst);
            pfree(child_off);
            pfree(cand_tier);
            pfree(attested);
            pfree(in_deg);
        } else {
            while (lp_idmap_count(cand) > 0) {
                CHECK_FOR_INTERRUPTS();
                size_t ncand = lp_idmap_count(cand);
                bool *keep = palloc0(ncand);
                for (size_t i = 0; i < ncand; i++) {
                    if (lp_idmap_find(attested_refs, lp_idmap_key(cand, i)) >= 0)
                        keep[i] = true;
                }

                if (ncand <= 4096 || (double)ncand * 64.0 < total_paths) {
                    lp_vec(lp_id) probe_ids = {0};
                    lp_vec(size_t) probe_idx = {0};
                    for (size_t i = 0; i < ncand; i++) {
                        if (!keep[i]) {
                            lp_push(&probe_ids, *lp_idmap_key(cand, i));
                            lp_push(&probe_idx, i);
                        }
                    }
                    for (size_t off = 0; off < probe_ids.n; off += 4096) {
                        CHECK_FOR_INTERRUPTS();
                        size_t chunk = Min((size_t)4096, probe_ids.n - off);
                        SweepHolderCtx hctx = {
                            .chunk_ids = probe_ids.v + off,
                            .chunk_idx = probe_idx.v + off,
                            .n = chunk,
                            .keep = keep
                        };
                        lp_pg_holders_direct(probe_ids.v + off, (int)chunk, NULL, 0,
                                             true, -1, 2, 3, 0, 0, sweep_holder_visit, &hctx);
                    }
                    lp_vec_free(&probe_ids);
                    lp_vec_free(&probe_idx);
                } else {
                    Snapshot rsnap = GetActiveSnapshot();
                    MemoryContext old_ctx = CurrentMemoryContext;
                    MemoryContext row_ctx = AllocSetContextCreate(old_ctx, "laplace_sweep_row", ALLOCSET_DEFAULT_SIZES);
                    for (int p = 0; p < n_path; p++) {
                        CHECK_FOR_INTERRUPTS();
                        Relation part = table_open(path_parts[p], AccessShareLock);
                        AttrNumber ae = get_attnum(path_parts[p], "entity");
                        AttrNumber ap = get_attnum(path_parts[p], "path");
                        TableScanDesc scan = table_beginscan(part, rsnap, 0, NULL);
                        TupleTableSlot *slot = table_slot_create(part, NULL);
                        while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
                            CHECK_FOR_INTERRUPTS();
                            bool ne = false, np = false;
                            Datum de = slot_getattr(slot, ae, &ne);
                            Datum dp = slot_getattr(slot, ap, &np);
                            if (!ne && !np) {
                                const lp_id *ent = (const lp_id *)DatumGetPointer(de);
                                MemoryContextSwitchTo(row_ctx);
                                int nv = 0;
                                lp_id *keys = lp_pg_path_keys(lp_pg_path_ewkb(dp), &nv);
                                for (int k = 0; k < nv; k++) {
                                    if (lp_id_eq(ent, &keys[k])) continue;
                                    int64 pos = lp_idmap_find(cand, &keys[k]);
                                    if (pos >= 0) keep[pos] = true;
                                }
                                MemoryContextSwitchTo(old_ctx);
                                MemoryContextReset(row_ctx);
                            }
                            ExecClearTuple(slot);
                        }
                        ExecDropSingleTupleTableSlot(slot);
                        table_endscan(scan);
                        table_close(part, NoLock);
                    }
                    MemoryContextDelete(row_ctx);
                }

                lp_vec(lp_id) to_delete = {0};
                lp_vec(lp_id) surviving = {0};
                for (size_t i = 0; i < ncand; i++) {
                    if (keep[i]) lp_push(&surviving, *lp_idmap_key(cand, i));
                    else lp_push(&to_delete, *lp_idmap_key(cand, i));
                }
                pfree(keep);

                if (!to_delete.n) {
                    lp_vec_free(&to_delete);
                    lp_vec_free(&surviving);
                    break;
                }

                lp_pg_attr_delete_ids_from_partitioned("consensus", "claim", native_id, to_delete.v, to_delete.n);
                lp_pg_attr_delete_ids_from_partitioned("physicality", "entity", native_id, to_delete.v, to_delete.n);
                deleted += lp_pg_attr_delete_ids_from_partitioned("entity", "id", native_id, to_delete.v, to_delete.n);
                lp_vec_free(&to_delete);

                lp_idmap_clear(cand);
                for (size_t i = 0; i < surviving.n; i++)
                    lp_idmap_put(cand, &surviving.v[i], NULL);
                lp_vec_free(&surviving);

                CommandCounterIncrement();
                PopActiveSnapshot();
                snap_pushed = false;
                PushActiveSnapshot(GetTransactionSnapshot());
                snap_pushed = true;
            }
        }
    } PG_FINALLY(); {
        if (snap_pushed) PopActiveSnapshot();
        lp_idmap_free(attested_refs);
    } PG_END_TRY();

    return deleted;
}

PG_FUNCTION_INFO_V1(laplace_sweep_orphans);
Datum laplace_sweep_orphans(PG_FUNCTION_ARGS)
{
    Oid att_oid = lp_pg_relation("attestation");
    Oid con_oid = lp_pg_relation("consensus");
    Oid path_oid = lp_pg_relation("physicality");
    Oid ent_oid = lp_pg_relation("entity");
    lp_pg_attr_require_rel_priv(att_oid, ACL_SELECT);
    lp_pg_attr_require_rel_priv(con_oid, ACL_SELECT | ACL_DELETE);
    lp_pg_attr_require_rel_priv(path_oid, ACL_SELECT | ACL_DELETE);
    lp_pg_attr_require_rel_priv(ent_oid, ACL_SELECT | ACL_DELETE);

    DirectFunctionCall2(pg_advisory_xact_lock_int4, Int32GetDatum(1279348803), Int32GetDatum(-2));
    LockRelationOid(att_oid, ShareRowExclusiveLock);

    Oid native_id = get_atttype(ent_oid, get_attnum(ent_oid, "id"));
    lp_idmap *cand = lp_idmap_new();
    if (PG_NARGS() > 0 && !PG_ARGISNULL(0)) {
        int nc = 0;
        lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &nc);
        for (int i = 0; i < nc; i++) lp_idmap_put(cand, &ids[i], NULL);
        pfree(ids);
    } else {
        const Oid *ent_parts = NULL;
        int n_ent = lp_pg_canonical_partitions("entity", &ent_parts, NULL, NULL, NULL);
        Snapshot snap = GetActiveSnapshot();
        for (int p = 0; p < n_ent; p++) {
            CHECK_FOR_INTERRUPTS();
            Relation part = table_open(ent_parts[p], AccessShareLock);
            AttrNumber aid = get_attnum(ent_parts[p], "id");
            TableScanDesc scan = table_beginscan(part, snap, 0, NULL);
            TupleTableSlot *slot = table_slot_create(part, NULL);
            while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
                CHECK_FOR_INTERRUPTS();
                bool nul = false;
                Datum dv = slot_getattr(slot, aid, &nul);
                if (!nul) {
                    lp_id id;
                    memcpy(id.b, DatumGetPointer(dv), sizeof(lp_id));
                    lp_idmap_put(cand, &id, NULL);
                }
                ExecClearTuple(slot);
            }
            ExecDropSingleTupleTableSlot(slot);
            table_endscan(scan);
            table_close(part, NoLock);
        }
    }

    int64 deleted = lp_idmap_count(cand) ? sweep_orphan_map(cand, native_id) : 0;
    lp_idmap_free(cand);
    PG_RETURN_INT64(deleted);
}

static void forget_collect_wit(const lp_id *id, const lp_id *lineage, double trust, void *context)
{
    (void)lineage; (void)trust;
    lp_vec(lp_id) *out = context;
    lp_push(out, *id);
}

typedef struct {
    lp_idmap *id_map;
    lp_idmap *rec_map;
    lp_idmap *witness_started_recs;
    lp_idmap *roots;
    bool invert;
} ForgetWitSelectCtx;

static void forget_wit_path_visit(const lp_id *id, Datum path, Datum mask, void *context)
{
    (void)mask;
    ForgetWitSelectCtx *c = context;
    bytea *ewkb = lp_pg_path_ewkb(path);
    lp_pg_path_ends ends = lp_pg_path_endpoints(ewkb);
    pfree(ewkb);

    bool matches_id = (lp_idmap_find(c->id_map, id) >= 0);
    bool matches_rec = (ends.found && lp_idmap_find(c->rec_map, &ends.first) >= 0);
    if (ends.found && lp_idmap_find(c->rec_map, &ends.first) >= 0)
        lp_idmap_put(c->witness_started_recs, &ends.first, NULL);

    if ((matches_id || matches_rec) != c->invert)
        lp_idmap_put(c->roots, id, NULL);
}

static void forget_rec_holder_visit(const PgHolderHit *hit, void *context)
{
    ForgetWitSelectCtx *c = context;
    bytea *ewkb = lp_pg_path_ewkb(hit->path);
    lp_pg_path_ends ends = lp_pg_path_endpoints(ewkb);
    pfree(ewkb);
    if (ends.found && lp_idmap_find(c->rec_map, &ends.first) >= 0 &&
        lp_idmap_find(c->witness_started_recs, &ends.first) < 0)
        lp_idmap_put(c->roots, &hit->entity, NULL);
}

typedef struct {
    lp_idmap *seen;
    lp_idmap *next;
    lp_idmap *claims;
    lp_mask claim_bit;
} ForgetBfsCtx;

static void forget_bfs_visit(const lp_id *id, Datum path, Datum mask, void *context)
{
    ForgetBfsCtx *c = context;
    bytea *ewkb = lp_pg_path_ewkb(path);
    int nv = 0;
    lp_id *keys = lp_pg_path_keys(ewkb, &nv);
    pfree(ewkb);
    for (int i = 0; i < nv; i++) {
        bool fresh = false;
        lp_idmap_put(c->seen, &keys[i], &fresh);
        if (fresh) lp_idmap_put(c->next, &keys[i], NULL);
    }
    if (keys) pfree(keys);

    if (c->claims && (lp_pg_phys_mask_w0(mask) & c->claim_bit) != 0 && lp_path_len(geo_of(path).p) >= 2)
        lp_idmap_put(c->claims, id, NULL);
}

/* Compare whole frontiers before fetching paths. A shared composition
 * retains all descendants, even when another path reaches it at a different
 * depth. The orphan sweep still checks incoming references outside both
 * sources. Structural sharing says nothing about the witness's votes. */
static lp_idmap *forget_advance(lp_idmap *frontier, lp_idmap *seen,
                                lp_idmap *other, lp_idmap *claims, lp_mask claim_bit)
{
    lp_idmap *next = lp_idmap_new();
    ForgetBfsCtx ctx = {.seen=seen, .next=next, .claims=claims, .claim_bit=claim_bit};
    const lp_id *keys = lp_idmap_keys(frontier);
    size_t n = lp_idmap_count(frontier);
    lp_id *unique = NULL;
    if (other && n) {
        unique = palloc_extended(sizeof(*unique) * n, MCXT_ALLOC_HUGE);
        size_t count = 0;
        for (size_t i = 0; i < n; i++)
            if (lp_idmap_find(other, keys+i) < 0) unique[count++] = keys[i];
        keys = unique;
        n = count;
    }
    if (n) lp_pg_lookup_paths(keys, n, claims != NULL, forget_bfs_visit, &ctx);
    if (unique) pfree(unique);
    lp_idmap_free(frontier);
    return next;
}

typedef struct {
    lp_id id;
    Oid partition;
} PartProbeItem;

static int part_probe_cmp(const void *a, const void *b)
{
    const PartProbeItem *x = a, *y = b;
    int c = (x->partition > y->partition) - (x->partition < y->partition);
    return c ? c : lp_id_cmp(&x->id, &y->id);
}

static void collect_present_consensus_claims(const lp_id *ids, size_t n, Oid native_id, lp_idmap *present_out)
{
    if (!n) return;

    Oid con_oid = lp_pg_relation("consensus");
    Relation parent = table_open(con_oid, AccessShareLock);
    PartitionKey pkey = RelationGetPartitionKey(parent);
    PartitionDesc pdesc = pkey ? RelationGetPartitionDesc(parent, true) : NULL;

    PartProbeItem *items = palloc_extended(sizeof(*items) * n, MCXT_ALLOC_HUGE);
    for (size_t i = 0; i < n; i++) {
        items[i] = (PartProbeItem){
            .id = ids[i],
            .partition = lp_pg_enrichment_partition(con_oid, pkey, pdesc, PointerGetDatum(&ids[i]))
        };
    }
    table_close(parent, NoLock);
    lp_sort(items, n, sizeof(*items), part_probe_cmp);

    const Oid *parts = NULL, *pks = NULL;
    int nparts = lp_pg_canonical_partitions("consensus", &parts, &pks, NULL, NULL);
    size_t array_ids = (MaxAllocSize - ARR_OVERHEAD_NONULLS(1)) / sizeof(lp_id);
    Snapshot snap = GetActiveSnapshot();

    for (size_t begin = 0; begin < n;) {
        CHECK_FOR_INTERRUPTS();
        size_t end = begin + 1;
        while (end < n && items[end].partition == items[begin].partition) end++;
        if (end - begin > array_ids) end = begin + array_ids;
        size_t len = end - begin;

        Oid partOid = items[begin].partition;
        Relation part = table_open(partOid, AccessShareLock);
        Oid pkOid = InvalidOid;
        for (int p = 0; p < nparts; p++) if (parts[p] == partOid) { pkOid = pks[p]; break; }
        if (!OidIsValid(pkOid)) pkOid = RelationGetPrimaryKeyIndex(part, false);
        if (!OidIsValid(pkOid)) ereport(ERROR, (errmsg("Native consensus: partition has no primary index")));
        Relation idx = index_open(pkOid, AccessShareLock);
        AttrNumber ac = get_attnum(partOid, "claim");

        Datum *vals = palloc(sizeof(Datum) * len);
        for (size_t k = 0; k < len; k++) vals[k] = PointerGetDatum(&items[begin + k].id);
        ArrayType *wanted = construct_array(vals, (int)len, native_id, sizeof(lp_id), false, TYPALIGN_CHAR);
        pfree(vals);

        Oid eq_op = get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
        ScanKeyData sk;
        ScanKeyEntryInitialize(&sk, SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                               idx->rd_indcollation[0], get_opcode(eq_op), PointerGetDatum(wanted));
        IndexScanDesc scan = index_beginscan(part, idx, snap, NULL, 1, 0);
        index_rescan(scan, &sk, 1, NULL, 0);
        TupleTableSlot *slot = table_slot_create(part, NULL);
        while (index_getnext_slot(scan, ForwardScanDirection, slot)) {
            bool nul = false;
            Datum vc = slot_getattr(slot, ac, &nul);
            if (!nul) lp_idmap_put(present_out, (const lp_id *)DatumGetPointer(vc), NULL);
            ExecClearTuple(slot);
        }
        ExecDropSingleTupleTableSlot(slot);
        index_endscan(scan);
        pfree(wanted);
        index_close(idx, NoLock);
        table_close(part, NoLock);
        begin = end;
    }
    pfree(items);
}

PG_FUNCTION_INFO_V1(laplace_forget_witnesses);
Datum laplace_forget_witnesses(PG_FUNCTION_ARGS)
{
    Oid att_oid = lp_pg_relation("attestation");
    Oid con_oid = lp_pg_relation("consensus");
    Oid path_oid = lp_pg_relation("physicality");
    Oid ent_oid = lp_pg_relation("entity");
    lp_pg_attr_require_rel_priv(att_oid, ACL_SELECT | ACL_DELETE);
    lp_pg_attr_require_rel_priv(con_oid, ACL_SELECT | ACL_INSERT | ACL_UPDATE | ACL_DELETE);
    lp_pg_attr_require_rel_priv(path_oid, ACL_SELECT | ACL_DELETE);
    lp_pg_attr_require_rel_priv(ent_oid, ACL_SELECT | ACL_DELETE);

    DirectFunctionCall2(pg_advisory_xact_lock_int4, Int32GetDatum(1279348803), Int32GetDatum(-2));
    LockRelationOid(att_oid, ShareRowExclusiveLock);

    Oid native_id = get_atttype(ent_oid, get_attnum(ent_oid, "id"));
    lp_idmap *id_map = lp_idmap_new();
    lp_idmap *rec_map = lp_idmap_new();
    if (PG_NARGS() > 0 && !PG_ARGISNULL(0)) {
        int n = 0; lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &n);
        for (int i = 0; i < n; i++) lp_idmap_put(id_map, &ids[i], NULL);
        pfree(ids);
    }
    lp_vec(lp_id) rec_vec = {0};
    if (PG_NARGS() > 1 && !PG_ARGISNULL(1)) {
        int n = 0; lp_id *recs = ids_of(PG_GETARG_ARRAYTYPE_P(1), &n);
        for (int i = 0; i < n; i++) {
            bool fresh = false;
            lp_idmap_put(rec_map, &recs[i], &fresh);
            if (fresh) lp_push(&rec_vec, recs[i]);
        }
        pfree(recs);
    }
    bool invert = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_BOOL(2) : false;
    bool has_exclude = (PG_NARGS() > 3 && !PG_ARGISNULL(3));
    lp_id exclude_trunk = {0};
    if (has_exclude) memcpy(exclude_trunk.b, DatumGetPointer(PG_GETARG_DATUM(3)), sizeof(lp_id));

    lp_vec(lp_id) attested_wits = {0};
    lp_pg_scan_all_witnesses(forget_collect_wit, &attested_wits);
    bool retained = false;
    for (size_t i=0; has_exclude && i<attested_wits.n; i++)
        if (lp_id_eq(&attested_wits.v[i], &exclude_trunk)) { retained=true; break; }

    lp_idmap *witness_started_recs = lp_idmap_new();
    lp_idmap *roots = lp_idmap_new();
    ForgetWitSelectCtx sctx = {
        .id_map = id_map,
        .rec_map = rec_map,
        .witness_started_recs = witness_started_recs,
        .roots = roots,
        .invert = invert
    };
    if (attested_wits.n > 0)
        lp_pg_lookup_paths(attested_wits.v, attested_wits.n, false, forget_wit_path_visit, &sctx);
    lp_vec_free(&attested_wits);

    if (!invert && rec_vec.n > 0)
        lp_pg_holders_direct(rec_vec.v, (int)rec_vec.n, NULL, 0, false, -1, -1, 3, 0, 1, forget_rec_holder_visit, &sctx);

    lp_vec_free(&rec_vec);
    lp_idmap_free(witness_started_recs);
    lp_idmap_free(id_map);
    lp_idmap_free(rec_map);

    lp_vec(lp_id) root_list = {0};
    for (size_t i = 0; i < lp_idmap_count(roots); i++) {
        const lp_id *r = lp_idmap_key(roots, i);
        if (has_exclude && lp_id_eq(r, &exclude_trunk)) continue;
        lp_push(&root_list, *r);
    }
    lp_idmap_free(roots);

    int64 wit_removed = (int64)root_list.n;
    int64 ent_removed = 0, stand_recomputed = 0, orphaned = 0;

    if (root_list.n > 0) {
        /* 1. Traverse downward structural closure from selected witness roots. */
        lp_idmap *seen = lp_idmap_new();
        lp_idmap *frontier = lp_idmap_new();
        lp_idmap *valid_claims = lp_idmap_new();
        for (size_t i = 0; i < root_list.n; i++) {
            lp_idmap_put(seen, &root_list.v[i], NULL);
            lp_idmap_put(frontier, &root_list.v[i], NULL);
        }
        lp_mask claim_bit = lp_pg_kind_mask(LP_KIND_CLAIM);
        lp_idmap *keep = NULL, *keep_frontier = NULL;
        if (retained) {
            keep = lp_idmap_new();
            keep_frontier = lp_idmap_new();
            lp_idmap_put(keep, &exclude_trunk, NULL);
            lp_idmap_put(keep_frontier, &exclude_trunk, NULL);
        }
        while (lp_idmap_count(frontier) > 0) {
            CHECK_FOR_INTERRUPTS();
            if (keep_frontier && lp_idmap_count(keep_frontier))
                keep_frontier = forget_advance(keep_frontier, keep, seen, NULL, 0);
            frontier = forget_advance(frontier, seen, keep, valid_claims, claim_bit);
        }
        lp_idmap_free(frontier);
        if (keep_frontier) lp_idmap_free(keep_frontier);

        /* Keep only candidates present in entity (matching JOIN entity in forget.c). */
        size_t nseen = lp_idmap_count(seen);
        const lp_id *seen_keys = lp_idmap_keys(seen);
        bool *present = palloc0(nseen ? nseen : 1);
        if (nseen > 0) lp_pg_present(seen_keys, nseen, present);
        lp_idmap *candidates = lp_idmap_new();
        for (size_t i = 0; i < nseen; i++)
            if (present[i] && (!keep || lp_idmap_find(keep, &seen_keys[i]) < 0))
                lp_idmap_put(candidates, &seen_keys[i], NULL);
        if (keep) lp_idmap_free(keep);
        pfree(present);
        lp_idmap_free(seen);

        /* Also inspect any consensus claims among candidates. */
        lp_idmap *cons_in_cand = lp_idmap_new();
        collect_present_consensus_claims(lp_idmap_keys(candidates), lp_idmap_count(candidates), native_id, cons_in_cand);
        lp_vec(lp_id) stale_cons = {0};
        for (size_t i = 0; i < lp_idmap_count(cons_in_cand); i++) {
            const lp_id *cid = lp_idmap_key(cons_in_cand, i);
            if (lp_idmap_find(valid_claims, cid) < 0)
                lp_push(&stale_cons, *cid);
        }
        lp_idmap_free(cons_in_cand);

        /* Filter valid_claims to those present in candidates. */
        lp_idmap *claims_to_replay = lp_idmap_new();
        uint16_t claim_buckets = 0;
        if (retained) {
            lp_pg_testimony_claims(root_list.v, root_list.n, claims_to_replay);
            for (size_t i=0; i<lp_idmap_count(claims_to_replay); i++)
                claim_buckets |= (uint16_t)(1u << (lp_idmap_key(claims_to_replay,i)->b[0] >> 4));
            elog(DEBUG1,"Laplace retirement: %zu structural candidates, %zu distinct testimony claims",
                 lp_idmap_count(candidates),lp_idmap_count(claims_to_replay));
        }
        for (size_t i = 0; i < lp_idmap_count(valid_claims); i++) {
            const lp_id *cid = lp_idmap_key(valid_claims, i);
            if (lp_idmap_find(candidates, cid) >= 0) {
                lp_idmap_put(claims_to_replay, cid, NULL);
                claim_buckets |= (uint16_t)(1u << (cid->b[0] >> 4));
            }
        }
        lp_idmap_free(valid_claims);

        /* 2. Delete attestation rows of the forgotten witness roots (claim rows + self-registrations). */
        lp_idmap *root_map = lp_idmap_new();
        for (size_t i = 0; i < root_list.n; i++) lp_idmap_put(root_map, &root_list.v[i], NULL);

        const Oid *att_parts = NULL, *att_pks = NULL;
        int n_att = lp_pg_canonical_partitions("attestation", &att_parts, &att_pks, NULL, NULL);
        if (retained || lp_idmap_count(candidates) > root_list.n) {
            /* Only claim entities (claims_to_replay + stale_cons) and witness self-registration
             * roots can appear as attestation.claim; non-claim words/paragraphs never do. */
            lp_idmap *del_keys_map = lp_idmap_new();
            for (size_t i = 0; i < lp_idmap_count(claims_to_replay); i++)
                lp_idmap_put(del_keys_map, lp_idmap_key(claims_to_replay, i), NULL);
            for (size_t i = 0; i < stale_cons.n; i++)
                lp_idmap_put(del_keys_map, &stale_cons.v[i], NULL);
            for (size_t i = 0; i < root_list.n; i++)
                lp_idmap_put(del_keys_map, &root_list.v[i], NULL);
            size_t ndel = lp_idmap_count(del_keys_map);

            Relation att_parent = table_open(att_oid, AccessShareLock);
            PartitionKey pkey = RelationGetPartitionKey(att_parent);
            PartitionDesc pdesc = pkey ? RelationGetPartitionDesc(att_parent, true) : NULL;
            PartProbeItem *pitems = palloc_extended(sizeof(*pitems) * ndel, MCXT_ALLOC_HUGE);
            for (size_t i = 0; i < ndel; i++) {
                const lp_id *kid = lp_idmap_key(del_keys_map, i);
                pitems[i] = (PartProbeItem){
                    .id = *kid,
                    .partition = lp_pg_enrichment_partition(att_oid, pkey, pdesc, PointerGetDatum(kid))
                };
            }
            table_close(att_parent, NoLock);
            lp_idmap_free(del_keys_map);
            lp_sort(pitems, ndel, sizeof(*pitems), part_probe_cmp);

            size_t array_ids = (MaxAllocSize - ARR_OVERHEAD_NONULLS(1)) / sizeof(lp_id);
            for (size_t begin = 0; begin < ndel;) {
                CHECK_FOR_INTERRUPTS();
                size_t end = begin + 1;
                while (end < ndel && pitems[end].partition == pitems[begin].partition) end++;
                Oid partOid = pitems[begin].partition;
                Oid pkOid = InvalidOid;
                for (int p = 0; p < n_att; p++) if (att_parts[p] == partOid) { pkOid = att_pks[p]; break; }
                PgRelWriter w;
                lp_pg_attr_writer_open(&w, partOid, false);
                if (!OidIsValid(pkOid)) pkOid = RelationGetPrimaryKeyIndex(w.rel, false);
                if (!OidIsValid(pkOid)) ereport(ERROR, (errmsg("Native attestation: partition has no primary index")));
                AttrNumber ac = get_attnum(partOid, "claim");
                AttrNumber aw = get_attnum(partOid, "witness");
                Relation idx = index_open(pkOid, AccessShareLock);
                Oid eq_op = get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
                RegProcedure eq_proc = get_opcode(eq_op);
                bool single_root_key = (root_list.n == 1 && idx->rd_index &&
                                        idx->rd_index->indnkeyatts >= 2 &&
                                        idx->rd_index->indkey.values[0] == ac &&
                                        idx->rd_index->indkey.values[1] == aw);
                int nkeys = single_root_key ? 2 : 1;
                Oid weq_op = single_root_key ? get_opfamily_member(idx->rd_opfamily[1], native_id, native_id, BTEqualStrategyNumber) : InvalidOid;
                RegProcedure weq_proc = single_root_key ? get_opcode(weq_op) : InvalidOid;
                IndexScanDesc iscan = index_beginscan(w.rel, idx, w.snap, NULL, nkeys, 0);
                lp_vec(ItemPointerData) tids = {0};
                for (size_t c0 = begin; c0 < end; c0 += array_ids) {
                    CHECK_FOR_INTERRUPTS();
                    size_t len = Min(array_ids, end - c0);
                    Datum *vals = palloc(sizeof(Datum) * len);
                    for (size_t k = 0; k < len; k++) vals[k] = PointerGetDatum(&pitems[c0 + k].id);
                    ArrayType *wanted = construct_array(vals, (int)len, native_id, sizeof(lp_id), false, TYPALIGN_CHAR);
                    pfree(vals);
                    ScanKeyData sk[2];
                    ScanKeyEntryInitialize(&sk[0], SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                                           idx->rd_indcollation[0], eq_proc, PointerGetDatum(wanted));
                    if (single_root_key) {
                        ScanKeyEntryInitialize(&sk[1], 0, 2, BTEqualStrategyNumber, native_id,
                                               idx->rd_indcollation[1], weq_proc, PointerGetDatum(&root_list.v[0]));
                    }
                    index_rescan(iscan, sk, nkeys, NULL, 0);
                    while (index_getnext_slot(iscan, ForwardScanDirection, w.old_slot)) {
                        bool nw = false;
                        Datum dw = slot_getattr(w.old_slot, aw, &nw);
                        if (!nw && lp_idmap_find(root_map, (const lp_id *)DatumGetPointer(dw)) >= 0)
                            lp_push(&tids, w.old_slot->tts_tid);
                        ExecClearTuple(w.old_slot);
                    }
                    pfree(wanted);
                }
                index_endscan(iscan);
                index_close(idx, NoLock);
                for (size_t k = 0; k < tids.n; k++) {
                    CHECK_FOR_INTERRUPTS();
                    lp_pg_attr_writer_delete_tid(&w, &tids.v[k]);
                }
                lp_vec_free(&tids);
                lp_pg_attr_writer_close(&w);
                begin = end;
            }
            pfree(pitems);
        } else {
            /* Synthetic witness with no stored physicality tree: check ~16 KB witness registry first so
             * forgetting unregistered/nonexistent synthetic witnesses never seqscans all 16 attestation partitions. */
            lp_idmap *reg_hits = lp_idmap_new();
            if (root_list.n > 0)
                lp_pg_lookup_witnesses(root_list.v, root_list.n, false, sweep_collect_witness_ref, reg_hits);
            bool any_registered = (lp_idmap_count(reg_hits) > 0);
            lp_idmap_free(reg_hits);
            for (int p = 0; any_registered && p < n_att; p++) {
                CHECK_FOR_INTERRUPTS();
                PgRelWriter w;
                lp_pg_attr_writer_open(&w, att_parts[p], false);
                AttrNumber aw = get_attnum(att_parts[p], "witness");
                Oid widx_oid = InvalidOid;
                List *idxs = RelationGetIndexList(w.rel);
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

                lp_vec(ItemPointerData) tids = {0};
                if (OidIsValid(widx_oid) && root_list.n > 0) {
                    Relation idx = index_open(widx_oid, AccessShareLock);
                    Oid eq_op = get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
                    RegProcedure eq_proc = get_opcode(eq_op);
                    IndexScanDesc scan = index_beginscan(w.rel, idx, w.snap, NULL, 1, 0);
                    const size_t array_ids = 4096;
                    for (size_t c0 = 0; c0 < root_list.n;) {
                        CHECK_FOR_INTERRUPTS();
                        size_t c1 = Min(root_list.n, c0 + array_ids);
                        size_t len = c1 - c0;
                        Datum *vals = palloc(sizeof(Datum) * len);
                        for (size_t k = 0; k < len; k++) vals[k] = PointerGetDatum(&root_list.v[c0 + k]);
                        ArrayType *wanted = construct_array(vals, (int)len, native_id, sizeof(lp_id), false, TYPALIGN_CHAR);
                        pfree(vals);
                        ScanKeyData sk;
                        ScanKeyEntryInitialize(&sk, SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                                               idx->rd_indcollation[0], eq_proc, PointerGetDatum(wanted));
                        index_rescan(scan, &sk, 1, NULL, 0);
                        while (index_getnext_slot(scan, ForwardScanDirection, w.old_slot)) {
                            CHECK_FOR_INTERRUPTS();
                            lp_push(&tids, w.old_slot->tts_tid);
                            ExecClearTuple(w.old_slot);
                        }
                        pfree(wanted);
                        c0 = c1;
                    }
                    index_endscan(scan);
                    index_close(idx, NoLock);
                } else {
                    TableScanDesc scan = table_beginscan(w.rel, w.snap, 0, NULL);
                    while (table_scan_getnextslot(scan, ForwardScanDirection, w.old_slot)) {
                        bool nw = false;
                        Datum dw = slot_getattr(w.old_slot, aw, &nw);
                        if (!nw && lp_idmap_find(root_map, (const lp_id *)DatumGetPointer(dw)) >= 0)
                            lp_push(&tids, w.old_slot->tts_tid);
                        ExecClearTuple(w.old_slot);
                    }
                    table_endscan(scan);
                }
                for (size_t k = 0; k < tids.n; k++) {
                    CHECK_FOR_INTERRUPTS();
                    lp_pg_attr_writer_delete_tid(&w, &tids.v[k]);
                }
                lp_vec_free(&tids);
                lp_pg_attr_writer_close(&w);
            }
        }
        lp_idmap_free(root_map);

        if (stale_cons.n > 0)
            lp_pg_attr_delete_ids_from_partitioned("consensus", "claim", native_id, stale_cons.v, stale_cons.n);
        lp_vec_free(&stale_cons);

        CommandCounterIncrement();

        /* 3. Recompute consensus standings for affected claims while closures are still intact. */
        size_t nclaims = lp_idmap_count(claims_to_replay);
        if (nclaims > 0) {
            lp_pg_attr_attest_stage_core(InvalidOid, native_id, claims_to_replay, claim_buckets);
            CommandCounterIncrement();

            lp_idmap *after_cons = lp_idmap_new();
            PushActiveSnapshot(GetTransactionSnapshot());
            collect_present_consensus_claims(lp_idmap_keys(claims_to_replay), nclaims, native_id, after_cons);
            PopActiveSnapshot();
            stand_recomputed = (int64)lp_idmap_count(after_cons);
            orphaned = (int64)nclaims - stand_recomputed;
            lp_idmap_free(after_cons);
        }
        lp_idmap_free(claims_to_replay);

        /* 4. Sweep newly orphaned closure entities. */
        ent_removed = sweep_orphan_map(candidates, native_id);
        lp_idmap_free(candidates);
    }

    lp_vec_free(&root_list);

    TupleDesc desc;
    if (get_call_result_type(fcinfo, NULL, &desc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR, (errmsg("laplace_forget_witnesses requires composite result")));
    Datum vals[4] = {
        Int64GetDatum(wit_removed),
        Int64GetDatum(ent_removed),
        Int64GetDatum(stand_recomputed),
        Int64GetDatum(orphaned)
    };
    bool nulls[4] = { false, false, false, false };
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(BlessTupleDesc(desc), vals, nulls)));
}
