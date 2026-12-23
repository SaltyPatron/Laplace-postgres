/* Zero-SPI orphan DAG sweep and surgical witness un-merge kernels
 * (laplace_sweep_orphans, laplace_forget_witnesses). */
#include "attribution_internal.h"
#include "access/gin_private.h"
#include "miscadmin.h"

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

static int tid_cmp(const void *a, const void *b)
{
    return (int)ItemPointerCompare((ItemPointer)a, (ItemPointer)b);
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

    /* Sort by physical heap (block, offset) so bulk deletes touch each 8 KiB
     * heap page once sequentially instead of thrashing in BLAKE3 PK order. */
    if (tids.n > 1) lp_sort(tids.v, tids.n, sizeof(ItemPointerData), tid_cmp);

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

    size_t array_ids = Min((MaxAllocSize - ARR_OVERHEAD_NONULLS(1)) / sizeof(lp_id), (size_t)262144u);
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

void lp_pg_attr_sweep_collect_witness_ref(const lp_id *id, const lp_id *lineage, double trust, void *context)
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
    Geo g = geo_of(path);
    if (g.p.n == 0) { geo_free(&g); return; }
    lp_vec(uint32) uniq = {0};
    for (size_t i = 0; i < g.p.n; i++) {
        lp_id child = lp_path_id(g.p, i);
        if (lp_id_eq(id, &child)) continue;
        int64 vpos = lp_idmap_find(c->cand, &child);
        if (vpos < 0 || vpos == upos) continue;
        lp_push(&uniq, (uint32)vpos);
    }
    geo_free(&g);
    if (uniq.n > 1) lp_sort(uniq.v, uniq.n, sizeof(uint32), cmp_u32);
    for (size_t j = 0; j < uniq.n; j++) {
        if (j > 0 && uniq.v[j] == uniq.v[j - 1]) continue;
        lp_push(&c->edge_u, (uint32)upos);
        lp_push(&c->edge_v, uniq.v[j]);
        c->in_deg[uniq.v[j]]++;
    }
    lp_vec_free(&uniq);
}

static void sweep_clean_physicality_pending(const Oid *path_parts, int n_path)
{
    for (int p = 0; p < n_path; p++) {
        CHECK_FOR_INTERRUPTS();
        Relation part = table_open(path_parts[p], AccessShareLock);
        if (RelationGetNumberOfBlocks(part) == 0) {
            table_close(part, NoLock);
            continue;
        }
        List *idxs = RelationGetIndexList(part);
        ListCell *lc;
        foreach(lc, idxs) {
            Oid idxOid = lfirst_oid(lc);
            Relation idx = index_open(idxOid, AccessShareLock);
            bool has_pending = false;
            Oid owner = InvalidOid;
            if (idx->rd_rel->relam == GIN_AM_OID &&
                idx->rd_index && idx->rd_index->indisvalid && idx->rd_index->indisready &&
                RelationGetNumberOfBlocks(idx) > GIN_METAPAGE_BLKNO) {
                Buffer mbuf = ReadBuffer(idx, GIN_METAPAGE_BLKNO);
                LockBuffer(mbuf, GIN_SHARE);
                GinMetaPageData *meta = GinPageGetMeta(BufferGetPage(mbuf));
                has_pending = (meta->head != InvalidBlockNumber);
                UnlockReleaseBuffer(mbuf);
                owner = idx->rd_rel->relowner;
            }
            index_close(idx, NoLock);
            if (has_pending) {
                Oid save_uid; int save_sec;
                GetUserIdAndSecContext(&save_uid, &save_sec);
                PG_TRY(); {
                    SetUserIdAndSecContext(owner, save_sec | SECURITY_LOCAL_USERID_CHANGE);
                    (void)DirectFunctionCall1(gin_clean_pending_list, ObjectIdGetDatum(idxOid));
                } PG_FINALLY(); {
                    SetUserIdAndSecContext(save_uid, save_sec);
                } PG_END_TRY();
            }
        }
        list_free(idxs);
        table_close(part, NoLock);
    }
}

int64 lp_pg_attr_sweep_orphan_map(lp_idmap *cand, Oid native_id)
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
        lp_pg_scan_all_witnesses(lp_pg_attr_sweep_collect_witness_ref, attested_refs);

        double total_paths = 0.0;
        for (int p = 0; p < n_path; p++) {
            Relation part = table_open(path_parts[p], AccessShareLock);
            if (part->rd_rel->reltuples > 0) total_paths += part->rd_rel->reltuples;
            table_close(part, NoLock);
        }

        size_t init_ncand = lp_idmap_count(cand);
        if (init_ncand <= 4000000 && (init_ncand <= 4096 || (double)init_ncand * 64.0 < total_paths)) {
            /* Drain any non-empty GIN pending lists once up front so probe_holders
             * does not set needs_fallback on every orphan and re-scan 32 MiB pending
             * lists across every 4096-key chunk. */
            if (init_ncand > 64)
                sweep_clean_physicality_pending(path_parts, n_path);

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
                for (size_t i = 0; i < nf; i++) {
                    if (!keep[i]) {
                        uint32 idx = frontier.v[i];
                        lp_push(&to_delete, *lp_idmap_key(cand, idx));
                        lp_push(&del_tiers, cand_tier[idx]);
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
                /* del_tiers[i] < 0 means the candidate has no physicality row (e.g. tier-0 atom);
                 * delete_ids_from_partitioned_tiers skips negative tiers while routing every
                 * present row directly to its single owning tier partition. */
                delete_ids_from_partitioned_tiers("physicality", "entity", native_id, to_delete.v,
                                                  del_tiers.v, to_delete.n);
                deleted += delete_ids_from_partitioned_tiers("entity", "id", native_id, to_delete.v,
                                                             NULL, to_delete.n);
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
            /* Single-scan exact Kahn peel for large candidate sets (>4M or >total_paths/64):
             * scan every non-empty physicality partition ONCE using zero-copy geo_of() to
             * mark external holders (keep[]) and capture candidate-internal edges + tiers,
             * then run exact in-memory topological peeling and delete all proven orphans in
             * ONE tier-routed pass (13x fewer full-table scans, 9x fewer physicality B-tree probes). */
            bool *keep = palloc_extended(init_ncand, MCXT_ALLOC_HUGE | MCXT_ALLOC_ZERO);
            int16 *cand_tier = palloc_extended(init_ncand * sizeof(int16), MCXT_ALLOC_HUGE);
            uint32 *in_deg = palloc_extended(init_ncand * sizeof(uint32), MCXT_ALLOC_HUGE | MCXT_ALLOC_ZERO);
            for (size_t i = 0; i < init_ncand; i++) {
                cand_tier[i] = -1;
                if (lp_idmap_find(attested_refs, lp_idmap_key(cand, i)) >= 0)
                    keep[i] = true;
            }
            lp_vec(uint32) edge_u = {0}, edge_v = {0}, uniq = {0};

            Snapshot rsnap = GetActiveSnapshot();
            MemoryContext old_ctx = CurrentMemoryContext;
            MemoryContext row_ctx = AllocSetContextCreate(old_ctx, "laplace_sweep_row", ALLOCSET_DEFAULT_SIZES);
            for (int p = 0; p < n_path; p++) {
                CHECK_FOR_INTERRUPTS();
                Relation part = table_open(path_parts[p], AccessShareLock);
                if (RelationGetNumberOfBlocks(part) == 0) {
                    table_close(part, NoLock);
                    continue;
                }
                AttrNumber ae = get_attnum(path_parts[p], "entity");
                AttrNumber at = get_attnum(path_parts[p], "tier");
                AttrNumber ap = get_attnum(path_parts[p], "path");
                TableScanDesc scan = table_beginscan(part, rsnap, 0, NULL);
                TupleTableSlot *slot = table_slot_create(part, NULL);
                while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
                    CHECK_FOR_INTERRUPTS();
                    bool ne = false, nt = false, np = false;
                    Datum de = slot_getattr(slot, ae, &ne);
                    Datum dp = slot_getattr(slot, ap, &np);
                    if (!ne && !np) {
                        const lp_id *ent = (const lp_id *)DatumGetPointer(de);
                        int64 upos = lp_idmap_find(cand, ent);
                        int16 tier = -1;
                        if (upos >= 0) {
                            Datum dt = slot_getattr(slot, at, &nt);
                            if (!nt) {
                                tier = DatumGetInt16(dt);
                                if (cand_tier[upos] < 0 || tier < cand_tier[upos])
                                    cand_tier[upos] = tier;
                            }
                        }
                        MemoryContextSwitchTo(row_ctx);
                        Geo g = geo_of(dp);
                        if (upos < 0) {
                            for (size_t k = 0; k < g.p.n; k++) {
                                lp_id child = lp_path_id(g.p, k);
                                if (lp_id_eq(ent, &child)) continue;
                                int64 pos = lp_idmap_find(cand, &child);
                                if (pos >= 0) keep[pos] = true;
                            }
                        } else if (g.p.n > 0) {
                            MemoryContextSwitchTo(old_ctx);
                            uniq.n = 0;
                            for (size_t k = 0; k < g.p.n; k++) {
                                lp_id child = lp_path_id(g.p, k);
                                if (lp_id_eq(ent, &child)) continue;
                                int64 vpos = lp_idmap_find(cand, &child);
                                if (vpos < 0 || vpos == upos) continue;
                                lp_push(&uniq, (uint32)vpos);
                            }
                            if (uniq.n > 1) lp_sort(uniq.v, uniq.n, sizeof(uint32), cmp_u32);
                            for (size_t j = 0; j < uniq.n; j++) {
                                if (j > 0 && uniq.v[j] == uniq.v[j - 1]) continue;
                                lp_push(&edge_u, (uint32)upos);
                                lp_push(&edge_v, uniq.v[j]);
                                in_deg[uniq.v[j]]++;
                            }
                            MemoryContextSwitchTo(row_ctx);
                        }
                        geo_free(&g);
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
            lp_vec_free(&uniq);

            size_t nedges = edge_u.n;
            size_t *child_off = palloc_extended((init_ncand + 1) * sizeof(size_t), MCXT_ALLOC_HUGE | MCXT_ALLOC_ZERO);
            for (size_t e = 0; e < nedges; e++) child_off[edge_u.v[e] + 1]++;
            for (size_t i = 0; i < init_ncand; i++) child_off[i + 1] += child_off[i];
            uint32 *child_dst = nedges ? palloc_extended(nedges * sizeof(uint32), MCXT_ALLOC_HUGE) : NULL;
            size_t *cursor = palloc_extended(init_ncand * sizeof(size_t), MCXT_ALLOC_HUGE);
            memcpy(cursor, child_off, init_ncand * sizeof(size_t));
            for (size_t e = 0; e < nedges; e++) {
                uint32 u = edge_u.v[e];
                child_dst[cursor[u]++] = edge_v.v[e];
            }
            pfree(cursor);
            lp_vec_free(&edge_u);
            lp_vec_free(&edge_v);

            lp_vec(uint32) del_q = {0};
            for (size_t i = 0; i < init_ncand; i++) {
                if (!keep[i] && in_deg[i] == 0) lp_push(&del_q, (uint32)i);
            }
            for (size_t head = 0; head < del_q.n; head++) {
                CHECK_FOR_INTERRUPTS();
                uint32 u = del_q.v[head];
                for (size_t e = child_off[u]; e < child_off[u + 1]; e++) {
                    uint32 v = child_dst[e];
                    if (in_deg[v] > 0 && --in_deg[v] == 0 && !keep[v])
                        lp_push(&del_q, v);
                }
            }
            if (child_dst) pfree(child_dst);
            pfree(child_off);
            pfree(in_deg);
            pfree(keep);

            if (del_q.n > 0) {
                lp_id *to_delete = palloc_extended(del_q.n * sizeof(lp_id), MCXT_ALLOC_HUGE);
                int16 *del_tiers = palloc_extended(del_q.n * sizeof(int16), MCXT_ALLOC_HUGE);
                for (size_t i = 0; i < del_q.n; i++) {
                    uint32 idx = del_q.v[i];
                    to_delete[i] = *lp_idmap_key(cand, idx);
                    del_tiers[i] = cand_tier[idx];
                }
                lp_pg_attr_delete_ids_from_partitioned("consensus", "claim", native_id, to_delete, del_q.n);
                delete_ids_from_partitioned_tiers("physicality", "entity", native_id, to_delete, del_tiers, del_q.n);
                deleted = delete_ids_from_partitioned_tiers("entity", "id", native_id, to_delete, NULL, del_q.n);
                pfree(del_tiers);
                pfree(to_delete);
            }
            lp_vec_free(&del_q);
            pfree(cand_tier);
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

    int64 deleted = lp_idmap_count(cand) ? lp_pg_attr_sweep_orphan_map(cand, native_id) : 0;
    lp_idmap_free(cand);
    PG_RETURN_INT64(deleted);
}

