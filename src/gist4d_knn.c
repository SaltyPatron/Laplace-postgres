#define tier_probes_close lp_pg_tier_probes_close
#define tier_probes_open lp_pg_tier_probes_open
#define tier_probes_match lp_pg_tier_probes_match
#include "gist4d_internal.h"

static bytea *make_point4d_geom(const double p[4]){
    bytea *g = palloc0(48);
    SET_VARSIZE(g, 48);
    uint8 *b = (uint8 *)g;
    b[7] = G2_VERSION | G2_Z | G2_M;
    uint32 type = 1, n = 1;
    memcpy(b + 8, &type, 4);
    memcpy(b + 12, &n, 4);
    memcpy(b + 16, p, 32);
    return g;
}

typedef struct { lp_id id; int16 tier; double p[4]; double distance; } KnnCand;
typedef struct {
    Relation part, idx;
    TupleTableSlot *slot;
    IndexScanDesc scan;
    AttrNumber a_id, a_coord;
    double bound;
    bool active;
} KnnPartScan;

static int knn_cand_better(const KnnCand *a, const KnnCand *b){
    if (isnan(a->distance) != isnan(b->distance)) return isnan(a->distance) ? 1 : -1;
    if (a->distance < b->distance) return -1;
    if (a->distance > b->distance) return 1;
    return memcmp(a->id.b, b->id.b, sizeof(lp_id));
}

static void knn_insert_topk(KnnCand *top, int *count, int k, const KnnCand *cand){
    for (int j = 0; j < *count; j++)
        if (memcmp(cand->id.b, top[j].id.b, sizeof(lp_id)) == 0) return;
    if (*count < k) {
        int i = (*count)++;
        while (i > 0 && knn_cand_better(cand, &top[i - 1]) < 0) {
            top[i] = top[i - 1];
            i--;
        }
        top[i] = *cand;
    } else if (knn_cand_better(cand, &top[k - 1]) < 0) {
        int i = k - 1;
        while (i > 0 && knn_cand_better(cand, &top[i - 1]) < 0) {
            top[i] = top[i - 1];
            i--;
        }
        top[i] = *cand;
    }
}

void lp_pg_tier_probes_close(TierPartProbe *probes, int nprobes){
    if (!probes) return;
    for (int i = 0; i < nprobes; i++) {
        if (BufferIsValid(probes[i].vmbuffer)) ReleaseBuffer(probes[i].vmbuffer);
        if (probes[i].scan) index_endscan(probes[i].scan);
        if (probes[i].slot) ExecDropSingleTupleTableSlot(probes[i].slot);
        if (probes[i].idx) index_close(probes[i].idx, NoLock);
        if (probes[i].part) table_close(probes[i].part, NoLock);
    }
    pfree(probes);
}

bool lp_pg_tier_probes_open(int16 min_tier, bool has_max_tier, int16 max_tier, Snapshot snap,
                             TierPartProbe **out_probes, int *out_n){
    *out_probes = NULL;
    *out_n = 0;
    if (min_tier <= 0) return false;
    Oid phys_oid = lp_pg_relation("physicality");
    const char *sel[] = { "entity", "tier" };
    const char *col = NULL;
    Relation parent = lp_pg_read_parent(phys_oid, &col, sel, 2);
    table_close(parent, NoLock);

    const Oid *p_parts = NULL, *p_pks = NULL;
    const int16 *min_t = NULL, *max_t = NULL;
    int n_canon = lp_pg_canonical_partitions("physicality", &p_parts, &p_pks, NULL, NULL);
    int n_bounds = lp_pg_canonical_tier_bounds("physicality", &min_t, &max_t);
    if (n_canon <= 0 || !p_parts || !p_pks) return false;
    bool use_bounds = (min_t != NULL && max_t != NULL && n_bounds == n_canon);
    int16 eff_max = has_max_tier ? max_tier : PG_INT16_MAX;

    TierPartProbe *probes = palloc0((Size)n_canon * sizeof(*probes));
    int nopen = 0;
    PG_TRY(); {
        for (int i = 0; i < n_canon; i++) {
            if (use_bounds && (max_t[i] < min_tier || min_t[i] > eff_max)) continue;
            if (!OidIsValid(p_pks[i])) continue;
            Relation part = table_open(p_parts[i], AccessShareLock);
            if (part->rd_rel->relkind == RELKIND_PARTITIONED_TABLE || RelationGetNumberOfBlocks(part) == 0) {
                table_close(part, NoLock);
                continue;
            }
            Relation idx = index_open(p_pks[i], AccessShareLock);
            Oid ent_type = get_atttype(p_parts[i], get_attnum(p_parts[i], "entity"));
            Oid eq_op = get_opfamily_member(idx->rd_opfamily[0], ent_type, ent_type, BTEqualStrategyNumber);
            if (!OidIsValid(eq_op)) {
                index_close(idx, NoLock);
                table_close(part, NoLock);
                continue;
            }
            TierPartProbe *pr = &probes[nopen++];
            pr->part = part;
            pr->idx = idx;
            pr->vmbuffer = InvalidBuffer;
            pr->a_tier = get_attnum(p_parts[i], "tier");
            pr->a_mask = get_attnum(p_parts[i], "mask");
            pr->mask_type = (pr->a_mask != InvalidAttrNumber) ? get_atttype(p_parts[i], pr->a_mask) : InvalidOid;
            pr->ent_type = ent_type;
            pr->eq_proc = get_opcode(eq_op);
            pr->eq_coll = idx->rd_indcollation[0];
            pr->known_tier = (use_bounds && min_t[i] == max_t[i]) ? min_t[i] : -1;
            pr->index_only = (pr->known_tier >= 0 && index_can_return(idx, 1));
            pr->slot = table_slot_create(part, NULL);
            pr->scan = index_beginscan(part, idx, snap, NULL, 1, 0);
        }
    } PG_CATCH(); {
        tier_probes_close(probes, nopen);
        PG_RE_THROW();
    } PG_END_TRY();
    *out_probes = probes;
    *out_n = nopen;
    return true;
}

static bool tier_probes_match_masked(TierPartProbe *probes, int nprobes, const lp_id *cid,
                                     int16 min_tier, bool has_max_tier, int16 max_tier,
                                     bool has_mask_filter, const lp_mask256 *req_mask, const lp_mask256 *forbid_mask,
                                     int16 *out_tier){
    if (lp_tier0_codepoint(lp_pg_tier0(), cid) >= 0) {
        if (has_mask_filter) return false;
        if (out_tier) *out_tier = 0;
        return 0 >= min_tier && (!has_max_tier || 0 <= max_tier);
    }
    for (int i = 0; i < nprobes; i++) {
        TierPartProbe *pr = &probes[i];
        ScanKeyData sk;
        ScanKeyEntryInitialize(&sk, 0, 1, BTEqualStrategyNumber, pr->ent_type,
                               pr->eq_coll, pr->eq_proc, PointerGetDatum(cid->b));
        index_rescan(pr->scan, &sk, 1, NULL, 0);
        if (!has_mask_filter && pr->index_only &&
            pr->known_tier >= min_tier && (!has_max_tier || pr->known_tier <= max_tier)) {
            ItemPointer tid;
            while ((tid = index_getnext_tid(pr->scan, ForwardScanDirection)) != NULL) {
                if (VM_ALL_VISIBLE(pr->part, ItemPointerGetBlockNumber(tid), &pr->vmbuffer)) {
                    if (out_tier) *out_tier = pr->known_tier;
                    return true;
                }
                if (index_fetch_heap(pr->scan, pr->slot)) {
                    ExecClearTuple(pr->slot);
                    if (out_tier) *out_tier = pr->known_tier;
                    return true;
                }
            }
            continue;
        }
        while (index_getnext_slot(pr->scan, ForwardScanDirection, pr->slot)) {
            bool isnull = true;
            Datum dt = slot_getattr(pr->slot, pr->a_tier, &isnull);
            int16 t = isnull ? -1 : DatumGetInt16(dt);
            bool mask_ok = true;
            if (has_mask_filter && pr->a_mask != InvalidAttrNumber) {
                bool mnull = true;
                Datum dm = slot_getattr(pr->slot, pr->a_mask, &mnull);
                lp_mask256 row_m; lp_mask256_zero(&row_m);
                if (!mnull) {
                    if (pr->mask_type == INT8OID) lp_mask256_from64((lp_mask)DatumGetInt64(dm), &row_m);
                    else memcpy(&row_m, DatumGetPointer(dm), sizeof(lp_mask256));
                }
                for (int w = 0; w < LP_MASK256_WORDS; w++) {
                    if ((row_m.w[w] & req_mask->w[w]) != req_mask->w[w] ||
                        (row_m.w[w] & forbid_mask->w[w]) != 0) {
                        mask_ok = false;
                        break;
                    }
                }
            }
            ExecClearTuple(pr->slot);
            if (mask_ok && t >= min_tier && (!has_max_tier || t <= max_tier)) {
                if (out_tier) *out_tier = t;
                return true;
            }
        }
    }
    return false;
}

bool lp_pg_tier_probes_match(TierPartProbe *probes, int nprobes, const lp_id *cid,
                              int16 min_tier, bool has_max_tier, int16 max_tier, int16 *out_tier){
    return tier_probes_match_masked(probes, nprobes, cid, min_tier, has_max_tier, max_tier,
                                    false, NULL, NULL, out_tier);
}

/* Only authorized candidates may establish a stopping distance. Delaying
 * proof for a batch leaves the bound looser, so it can only add work. */
typedef struct {
    const lp_id *witnesses;
    int nwitnesses;
    KnnCand *pending;
    lp_id *ids;
    bool *allowed;
    size_t n, window;
} KnnProof;

static void knn_prove(KnnProof *proof, KnnCand *top, int *count, int k){
    if (!proof || !proof->n) return;
    lp_pg_filter_witness_entities(proof->ids, proof->n, proof->witnesses, proof->nwitnesses, proof->allowed);
    for (size_t i=0; i<proof->n; i++)
        if (proof->allowed[i]) knn_insert_topk(top, count, k, &proof->pending[i]);
    proof->n=0;
}

static void knn_advance_partition(KnnPartScan *sc, const double query[4], const double uquery[4],
                                  bool angular, int16 min_tier, bool has_max_tier, int16 max_tier,
                                  TierPartProbe *tprobes, int ntprobes, bool use_tprobes,
                                  bool has_mask_filter, const lp_mask256 *req_mask, const lp_mask256 *forbid_mask,
                                  const lp_id *exclude_id, KnnCand *top, int *count, int k, KnnProof *proof){
    while (index_getnext_slot(sc->scan, ForwardScanDirection, sc->slot)) {
        CHECK_FOR_INTERRUPTS();
        bool ni = false, nc = false;
        Datum di = slot_getattr(sc->slot, sc->a_id, &ni);
        Datum dc = slot_getattr(sc->slot, sc->a_coord, &nc);
        int16 tier = -1;
        if (ni || nc)
            ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION), errmsg("laplace_knn4d: null entity geometry metadata")));
        double bound = (!sc->scan->xs_orderbynulls || !sc->scan->xs_orderbynulls[0])
            ? DatumGetFloat8(sc->scan->xs_orderbyvals[0]) : INFINITY;
        const double *cp = point_of(dc);
        double dist;
        if (angular) {
            double uc[4];
            direction_of(cp, uc);
            dist = angle_of_chord(lp_distance4(uc, uquery));
        } else {
            dist = lp_distance4(query, cp);
        }
        const uint8 *id_bytes = (const uint8 *)DatumGetPointer(di);
        bool id_ok = !exclude_id || memcmp(id_bytes, exclude_id->b, sizeof(lp_id)) != 0;
        bool competitive = !(*count >= k && !isnan(dist) && dist > top[k - 1].distance);
        bool tier_ok = true;
        if (id_ok && competitive && !isnan(dist) && (min_tier > 0 || has_max_tier || has_mask_filter)) {
            lp_id cid;
            memcpy(cid.b, id_bytes, sizeof(lp_id));
            if (use_tprobes) {
                tier_ok = tier_probes_match_masked(tprobes, ntprobes, &cid, min_tier, has_max_tier, max_tier,
                                                   has_mask_filter, req_mask, forbid_mask, &tier);
            } else if (lp_tier0_codepoint(lp_pg_tier0(), &cid) >= 0) {
                tier = 0;
                tier_ok = !has_mask_filter && tier >= min_tier && (!has_max_tier || tier <= max_tier);
            } else {
                int16 pt = -1;
                lp_pg_lookup_entity_tiers(&cid, 1, &pt);
                tier = pt >= 0 ? pt : 0;
                tier_ok = !has_mask_filter && tier >= min_tier && (!has_max_tier || tier <= max_tier);
            }
        }
        if (tier_ok && id_ok && competitive && !isnan(dist)) {
            KnnCand cand = { .tier = tier, .distance = dist };
            memcpy(cand.id.b, id_bytes, sizeof(lp_id));
            memcpy(cand.p, cp, sizeof(cand.p));
            if (proof) {
                proof->ids[proof->n] = cand.id;
                proof->pending[proof->n++] = cand;
                if (proof->n >= proof->window) knn_prove(proof, top, count, k);
            } else knn_insert_topk(top, count, k, &cand);
        }
        ExecClearTuple(sc->slot);
        sc->bound = isnan(bound) ? dist : bound;
        if (isnan(sc->bound)) {
            sc->active = false;
            return;
        }
        /* Stop once the lower bound exceeds the current k-th best distance;
         * otherwise keep pulling in best-first GiST order if filtered out. */
        if (*count >= k && !isnan(sc->bound) && sc->bound > top[k - 1].distance) {
            sc->active = false;
            return;
        }
        sc->active = true;
        return;
    }
    sc->active = false;
}

typedef struct { lp_id id; int64 hilbert; int16 tier; } HilbSeed;
typedef struct { lp_id id; int16 tier; } HilbBallCand;
typedef struct {
    Relation part, idx;
    IndexScanDesc scan;
    TupleTableSlot *slot;
    Buffer vmbuffer;
    AttrNumber a_id, a_hilb;
    bool index_only;
} HilbPartHandle;

static int hilb_seed_cmp_asc(const void *a, const void *b){
    const HilbSeed *x = a, *y = b;
    if (x->hilbert != y->hilbert) return x->hilbert < y->hilbert ? -1 : 1;
    return memcmp(x->id.b, y->id.b, sizeof(lp_id));
}
static int hilb_seed_cmp_desc(const void *a, const void *b){
    const HilbSeed *x = a, *y = b;
    if (x->hilbert != y->hilbert) return x->hilbert > y->hilbert ? -1 : 1;
    return -memcmp(x->id.b, y->id.b, sizeof(lp_id));
}
static void hilb_seed_insert(HilbSeed *buf, int *cnt, int cap, const HilbSeed *item, bool desc){
    if (*cnt < cap) {
        int i = (*cnt)++;
        while (i > 0 && (desc ? hilb_seed_cmp_desc(item, &buf[i - 1]) : hilb_seed_cmp_asc(item, &buf[i - 1])) < 0) {
            buf[i] = buf[i - 1]; i--;
        }
        buf[i] = *item;
    } else if ((desc ? hilb_seed_cmp_desc(item, &buf[cap - 1]) : hilb_seed_cmp_asc(item, &buf[cap - 1])) < 0) {
        int i = cap - 1;
        while (i > 0 && (desc ? hilb_seed_cmp_desc(item, &buf[i - 1]) : hilb_seed_cmp_asc(item, &buf[i - 1])) < 0) {
            buf[i] = buf[i - 1]; i--;
        }
        buf[i] = *item;
    }
}
static bool knn_cand_tier_ok(const lp_id *cid, int16 min_tier, bool has_max_tier, int16 max_tier,
                             TierPartProbe *tprobes, int ntprobes, bool use_tprobes,
                             bool has_mask_filter, const lp_mask256 *req_mask, const lp_mask256 *forbid_mask,
                             int16 *out_tier){
    if (min_tier <= 0 && !has_max_tier && !has_mask_filter) {
        if (out_tier) *out_tier = -1;
        return true;
    }
    if (use_tprobes)
        return tier_probes_match_masked(tprobes, ntprobes, cid, min_tier, has_max_tier, max_tier,
                                        has_mask_filter, req_mask, forbid_mask, out_tier);
    if (lp_tier0_codepoint(lp_pg_tier0(), cid) >= 0) {
        if (out_tier) *out_tier = 0;
        return !has_mask_filter && 0 >= min_tier && (!has_max_tier || 0 <= max_tier);
    }
    if (has_max_tier && max_tier == 0) return false;
    int16 pt = -1;
    lp_pg_lookup_entity_tiers(cid, 1, &pt);
    int16 t = pt >= 0 ? pt : 0;
    if (out_tier) *out_tier = t;
    return !has_mask_filter && t >= min_tier && (!has_max_tier || t <= max_tier);
}

/* Exact Euclidean 4D kNN fast path over entity_hilbert + lp_hilbert4_ball_ranges:
 * Phase A seeds k upper + k lower Hilbert neighbors (index-only B-tree seek) to
 * obtain a proven exact upper bound R on the k-th nearest neighbor distance.
 * Phase B covers B^4 intersect Ball(query, R) using lp_hilbert4_ball_ranges
 * and verifies all points inside the cover via index-only B-tree range scans.
 * Returns true if exact kNN completed; returns false (leaving top[] seeded with
 * tight radius R) if the Hilbert ball exceeds the scan cap so GiST finishes cleanly. */
static bool knn4d_try_hilbert_ball(Oid hilb_parent_idx, const Oid *parts, int nparts, Snapshot snap,
                                   const double query[4], int k, int16 min_tier, bool has_max_tier, int16 max_tier,
                                   TierPartProbe *tprobes, int ntprobes, bool use_tprobes,
                                   bool has_mask_filter, const lp_mask256 *req_mask, const lp_mask256 *forbid_mask,
                                   const lp_id *exclude_id, KnnCand *top, int *found_out){
    enum { HILB_SEED_SCAN_CAP = 2048, HILB_BALL_SCAN_CAP = 16384, HILB_RANGE_CAP = 64 };
    lp_coord qcoord;
    lp_coord_trunc(query, &qcoord);
    if (!lp_coord_inside(&qcoord)) return false;
    int64 anchor_key = (int64)lp_hilbert_key(lp_hilbert4(&qcoord));

    HilbPartHandle *handles = palloc0((Size)nparts * sizeof(*handles));
    HilbSeed *upper = palloc((Size)k * sizeof(*upper));
    HilbSeed *lower = palloc((Size)k * sizeof(*lower));
    int n_upper = 0, n_lower = 0;
    size_t seed_scanned = 0;
    bool seed_overflow = false;
    bool completed = false;
    lp_idmap *seen = lp_idmap_new();
    lp_vec(HilbBallCand) ball = {0};

    PG_TRY(); {
        for (int p = 0; p < nparts && !seed_overflow; p++) {
            HilbPartHandle *h = &handles[p];
            h->vmbuffer = InvalidBuffer;
            h->part = table_open(parts[p], AccessShareLock);
            h->a_id = get_attnum(parts[p], "id");
            h->a_hilb = get_attnum(parts[p], "hilbert");
            Oid ioid = index_get_partition(h->part, hilb_parent_idx);
            if (!OidIsValid(ioid)) { completed = false; goto cleanup_hilb; }
            h->idx = index_open(ioid, AccessShareLock);
            if (h->idx->rd_rel->relam != BTREE_AM_OID || !h->idx->rd_index->indisvalid ||
                h->idx->rd_index->indnkeyatts < 2 || h->idx->rd_index->indkey.values[0] != h->a_hilb ||
                h->idx->rd_index->indkey.values[1] != h->a_id) {
                completed = false; goto cleanup_hilb;
            }
            h->index_only = index_can_return(h->idx, 1) && index_can_return(h->idx, 2);
            h->slot = table_slot_create(h->part, NULL);
            h->scan = index_beginscan(h->part, h->idx, snap, NULL, 1, 0);
            if (h->index_only) h->scan->xs_want_itup = true;

            /* Phase A: upper (>= anchor_key) and lower (< anchor_key) seeks. */
            ScanKeyData sk;
            ScanKeyEntryInitialize(&sk, 0, 1, BTGreaterEqualStrategyNumber, INT8OID,
                                   h->idx->rd_indcollation[0], F_INT8GE, Int64GetDatum(anchor_key));
            index_rescan(h->scan, &sk, 1, NULL, 0);
            for (;;) {
                CHECK_FOR_INTERRUPTS();
                bool ni = true, nh = true;
                Datum dh, di;
                if (h->index_only) {
                    ItemPointer tid = index_getnext_tid(h->scan, ForwardScanDirection);
                    if (!tid) break;
                    if (++seed_scanned > HILB_SEED_SCAN_CAP) { seed_overflow = true; break; }
                    if (!VM_ALL_VISIBLE(h->part, ItemPointerGetBlockNumber(tid), &h->vmbuffer)) {
                        if (!index_fetch_heap(h->scan, h->slot)) continue;
                        ExecClearTuple(h->slot);
                    }
                    dh = index_getattr(h->scan->xs_itup, 1, h->scan->xs_itupdesc, &nh);
                    di = index_getattr(h->scan->xs_itup, 2, h->scan->xs_itupdesc, &ni);
                } else {
                    if (!index_getnext_slot(h->scan, ForwardScanDirection, h->slot)) break;
                    if (++seed_scanned > HILB_SEED_SCAN_CAP) { ExecClearTuple(h->slot); seed_overflow = true; break; }
                    di = slot_getattr(h->slot, h->a_id, &ni);
                    dh = slot_getattr(h->slot, h->a_hilb, &nh);
                }
                if (!ni && !nh) {
                    HilbSeed cand = { .hilbert = DatumGetInt64(dh), .tier = -1 };
                    memcpy(cand.id.b, DatumGetPointer(di), sizeof(lp_id));
                    if (!h->index_only) ExecClearTuple(h->slot);
                    if (exclude_id && lp_id_eq(&cand.id, exclude_id)) continue;
                    if (n_upper >= k && hilb_seed_cmp_asc(&cand, &upper[k - 1]) >= 0) break;
                    if (!knn_cand_tier_ok(&cand.id, min_tier, has_max_tier, max_tier, tprobes, ntprobes, use_tprobes,
                                          has_mask_filter, req_mask, forbid_mask, &cand.tier)) continue;
                    hilb_seed_insert(upper, &n_upper, k, &cand, false);
                } else if (!h->index_only) ExecClearTuple(h->slot);
            }

            if (!seed_overflow) {
                ScanKeyEntryInitialize(&sk, 0, 1, BTLessStrategyNumber, INT8OID,
                                       h->idx->rd_indcollation[0], F_INT8LT, Int64GetDatum(anchor_key));
                index_rescan(h->scan, &sk, 1, NULL, 0);
                for (;;) {
                    CHECK_FOR_INTERRUPTS();
                    bool ni = true, nh = true;
                    Datum dh, di;
                    if (h->index_only) {
                        ItemPointer tid = index_getnext_tid(h->scan, BackwardScanDirection);
                        if (!tid) break;
                        if (++seed_scanned > HILB_SEED_SCAN_CAP) { seed_overflow = true; break; }
                        if (!VM_ALL_VISIBLE(h->part, ItemPointerGetBlockNumber(tid), &h->vmbuffer)) {
                            if (!index_fetch_heap(h->scan, h->slot)) continue;
                            ExecClearTuple(h->slot);
                        }
                        dh = index_getattr(h->scan->xs_itup, 1, h->scan->xs_itupdesc, &nh);
                        di = index_getattr(h->scan->xs_itup, 2, h->scan->xs_itupdesc, &ni);
                    } else {
                        if (!index_getnext_slot(h->scan, BackwardScanDirection, h->slot)) break;
                        if (++seed_scanned > HILB_SEED_SCAN_CAP) { ExecClearTuple(h->slot); seed_overflow = true; break; }
                        di = slot_getattr(h->slot, h->a_id, &ni);
                        dh = slot_getattr(h->slot, h->a_hilb, &nh);
                    }
                    if (!ni && !nh) {
                        HilbSeed cand = { .hilbert = DatumGetInt64(dh), .tier = -1 };
                        memcpy(cand.id.b, DatumGetPointer(di), sizeof(lp_id));
                        if (!h->index_only) ExecClearTuple(h->slot);
                        if (exclude_id && lp_id_eq(&cand.id, exclude_id)) continue;
                        if (n_lower >= k && hilb_seed_cmp_desc(&cand, &lower[k - 1]) >= 0) break;
                        if (!knn_cand_tier_ok(&cand.id, min_tier, has_max_tier, max_tier, tprobes, ntprobes, use_tprobes,
                                              has_mask_filter, req_mask, forbid_mask, &cand.tier)) continue;
                        hilb_seed_insert(lower, &n_lower, k, &cand, true);
                    } else if (!h->index_only) ExecClearTuple(h->slot);
                }
            }
            index_endscan(h->scan);
            h->scan = NULL;
        }
        if (seed_overflow) { completed = false; goto cleanup_hilb; }

        int n_seed = n_upper + n_lower;
        if (n_seed > 0) {
            lp_idmap *coords = lp_idmap_sized(sizeof(PgCoord4));
            for (int i = 0; i < n_upper; i++) { lp_idmap_put(coords, &upper[i].id, NULL); lp_idmap_put(seen, &upper[i].id, NULL); }
            for (int i = 0; i < n_lower; i++) { lp_idmap_put(coords, &lower[i].id, NULL); lp_idmap_put(seen, &lower[i].id, NULL); }
            lp_pg_coords_load(coords);
            for (int i = 0; i < n_upper; i++) {
                const PgCoord4 *c = lp_idmap_lookup(coords, &upper[i].id);
                if (!c || !c->has) continue;
                double dist = lp_distance4(query, c->x);
                if (isnan(dist)) continue;
                KnnCand kc = { .id = upper[i].id, .tier = upper[i].tier, .distance = dist };
                memcpy(kc.p, c->x, sizeof(kc.p));
                knn_insert_topk(top, found_out, k, &kc);
            }
            for (int i = 0; i < n_lower; i++) {
                const PgCoord4 *c = lp_idmap_lookup(coords, &lower[i].id);
                if (!c || !c->has) continue;
                double dist = lp_distance4(query, c->x);
                if (isnan(dist)) continue;
                KnnCand kc = { .id = lower[i].id, .tier = lower[i].tier, .distance = dist };
                memcpy(kc.p, c->x, sizeof(kc.p));
                knn_insert_topk(top, found_out, k, &kc);
            }
            lp_idmap_free(coords);
        }

        /* Exhausted both directions across all partitions with fewer than k matching entities. */
        if (n_upper < k && n_lower < k) {
            completed = true;
            goto cleanup_hilb;
        }
        if (*found_out < k || !isfinite(top[k - 1].distance)) {
            completed = false;
            goto cleanup_hilb;
        }

        /* Phase B: exact Euclidean ball cover over Hilbert intervals. */
        double qx[4];
        lp_coord_xyzm(&qcoord, qx);
        double snap_err = lp_distance4(query, qx);
        double radius = top[k - 1].distance + (isfinite(snap_err) ? snap_err : 0.0) + 1e-12;
        lp_hrange ranges[HILB_RANGE_CAP];
        size_t nr = lp_hilbert4_ball_ranges(&qcoord, radius, ranges, HILB_RANGE_CAP);
        if (nr == 0) { completed = false; goto cleanup_hilb; }

        size_t scanned = 0;
        bool overflow = false;
        for (int p = 0; p < nparts && !overflow; p++) {
            HilbPartHandle *h = &handles[p];
            h->scan = index_beginscan(h->part, h->idx, snap, NULL, 2, 0);
            if (h->index_only) h->scan->xs_want_itup = true;
            for (size_t r = 0; r < nr && !overflow; r++) {
                int64 lo_s = (int64)lp_hilbert_key(ranges[r].lo);
                int64 hi_s = (int64)lp_hilbert_key(ranges[r].hi);
                ScanKeyData rsk[2];
                ScanKeyEntryInitialize(&rsk[0], 0, 1, BTGreaterEqualStrategyNumber, INT8OID,
                                       h->idx->rd_indcollation[0], F_INT8GE, Int64GetDatum(lo_s));
                ScanKeyEntryInitialize(&rsk[1], 0, 1, BTLessEqualStrategyNumber, INT8OID,
                                       h->idx->rd_indcollation[0], F_INT8LE, Int64GetDatum(hi_s));
                index_rescan(h->scan, rsk, 2, NULL, 0);
                for (;;) {
                    CHECK_FOR_INTERRUPTS();
                    bool ni = true;
                    Datum di;
                    if (h->index_only) {
                        ItemPointer tid = index_getnext_tid(h->scan, ForwardScanDirection);
                        if (!tid) break;
                        if (++scanned > HILB_BALL_SCAN_CAP) { overflow = true; break; }
                        if (!VM_ALL_VISIBLE(h->part, ItemPointerGetBlockNumber(tid), &h->vmbuffer)) {
                            if (!index_fetch_heap(h->scan, h->slot)) continue;
                            ExecClearTuple(h->slot);
                        }
                        di = index_getattr(h->scan->xs_itup, 2, h->scan->xs_itupdesc, &ni);
                    } else {
                        if (!index_getnext_slot(h->scan, ForwardScanDirection, h->slot)) break;
                        if (++scanned > HILB_BALL_SCAN_CAP) { ExecClearTuple(h->slot); overflow = true; break; }
                        di = slot_getattr(h->slot, h->a_id, &ni);
                    }
                    if (!ni) {
                        lp_id cid;
                        memcpy(cid.b, DatumGetPointer(di), sizeof(lp_id));
                        if (!h->index_only) ExecClearTuple(h->slot);
                        if (exclude_id && lp_id_eq(&cid, exclude_id)) continue;
                        bool fresh = false;
                        lp_idmap_put(seen, &cid, &fresh);
                        if (!fresh) continue;
                        int16 tier = -1;
                        if (!knn_cand_tier_ok(&cid, min_tier, has_max_tier, max_tier, tprobes, ntprobes, use_tprobes,
                                              has_mask_filter, req_mask, forbid_mask, &tier)) continue;
                        lp_push(&ball, ((HilbBallCand){ .id = cid, .tier = tier }));
                    } else if (!h->index_only) ExecClearTuple(h->slot);
                }
            }
            index_endscan(h->scan);
            h->scan = NULL;
        }

        if (!overflow) {
            if (ball.n > 0) {
                lp_idmap *coords = lp_idmap_sized(sizeof(PgCoord4));
                for (size_t i = 0; i < ball.n; i++) lp_idmap_put(coords, &ball.v[i].id, NULL);
                lp_pg_coords_load(coords);
                for (size_t i = 0; i < ball.n; i++) {
                    const PgCoord4 *c = lp_idmap_lookup(coords, &ball.v[i].id);
                    if (!c || !c->has) continue;
                    double dist = lp_distance4(query, c->x);
                    if (isnan(dist)) continue;
                    KnnCand kc = { .id = ball.v[i].id, .tier = ball.v[i].tier, .distance = dist };
                    memcpy(kc.p, c->x, sizeof(kc.p));
                    knn_insert_topk(top, found_out, k, &kc);
                }
                lp_idmap_free(coords);
            }
            completed = true;
        }
cleanup_hilb:;
    } PG_FINALLY(); {
        lp_vec_free(&ball);
        lp_idmap_free(seen);
        pfree(lower);
        pfree(upper);
        for (int p = 0; p < nparts; p++) {
            if (BufferIsValid(handles[p].vmbuffer)) ReleaseBuffer(handles[p].vmbuffer);
            if (handles[p].scan) index_endscan(handles[p].scan);
            if (handles[p].slot) ExecDropSingleTupleTableSlot(handles[p].slot);
            if (handles[p].idx) index_close(handles[p].idx, NoLock);
            if (handles[p].part) table_close(handles[p].part, NoLock);
        }
        pfree(handles);
    } PG_END_TRY();
    return completed;
}

static int lp_pg_knn4d_impl(const double query[4], int k, bool angular, int16 min_tier, bool has_max_tier, int16 max_tier,
                            bool has_mask_filter, const lp_mask256 *req_mask, const lp_mask256 *forbid_mask,
                            const lp_id *exclude_id, PgKnnHit *out, MemoryContext result_ctx, KnnProof *proof){
    if (k <= 0 || (has_max_tier && min_tier > max_tier)) return 0;
    Oid target = lp_pg_relation("entity");
    const char *selected[] = {"id", "coord"};
    const char *column;
    Relation parent = lp_pg_read_parent(target, &column, selected, 2);
    Oid geom_oid = get_atttype(target, get_attnum(target, "coord"));
    bool atom_only = (has_max_tier && max_tier == 0 && !has_mask_filter);
    Oid hilb_parent_idx = !angular ? get_relname_relid(atom_only ? "entity_atom_hilbert" : "entity_hilbert", RelationGetNamespace(parent)) : InvalidOid;
    table_close(parent, NoLock);

    const Oid *parts = NULL, *aux = NULL;
    int nparts = lp_pg_canonical_partitions("entity", &parts, NULL, &aux, NULL);

    bytea *qgeom = make_point4d_geom(query);
    Datum qdatum = PointerGetDatum(qgeom);
    double uquery[4];
    if (angular) direction_of(query, uquery);
    if (angular && isnan(uquery[0])) { pfree(qgeom); return 0; }

    KnnPartScan *scans = palloc0((Size)nparts * sizeof(*scans));
    KnnCand *top = palloc((Size)k * sizeof(*top));
    int found = 0;
    Snapshot snap = GetActiveSnapshot();
    int active_count = 0;
    TierPartProbe *tprobes = NULL;
    int ntprobes = 0;
    bool use_tprobes = false;

    PG_TRY(); {
        if (!atom_only && (min_tier > 0 || has_max_tier || has_mask_filter))
            use_tprobes = tier_probes_open(min_tier > 0 ? min_tier : 1, has_max_tier, max_tier, snap, &tprobes, &ntprobes);
        bool hilb_done = false;
        if (!angular && !proof && OidIsValid(hilb_parent_idx)) {
            hilb_done = knn4d_try_hilbert_ball(hilb_parent_idx, parts, nparts, snap, query, k,
                                               min_tier, has_max_tier, max_tier, tprobes, ntprobes, use_tprobes,
                                               has_mask_filter, req_mask, forbid_mask, exclude_id, top, &found);
        }
        if (!hilb_done) {
        for (int p = 0; p < nparts; p++) {
            KnnPartScan *sc = &scans[p];
            Oid gist_oid = aux[p];
            StrategyNumber strat = angular ? LAPLACE_KNN_ANGULAR : LAPLACE_KNN;
            if (!OidIsValid(gist_oid))
                ereport(ERROR, (errmsg("laplace_knn4d: entity partition missing canonical laplace_point4d_ops GiST index")));
            sc->part = table_open(parts[p], AccessShareLock);
            sc->idx = index_open(gist_oid, AccessShareLock);
            sc->a_id = get_attnum(parts[p], "id");
            sc->a_coord = get_attnum(parts[p], "coord");
            Oid dist_op = get_opfamily_member(sc->idx->rd_opfamily[0], geom_oid, geom_oid, strat);
            if (!OidIsValid(dist_op))
                ereport(ERROR, (errmsg("laplace_knn4d: GiST opfamily missing distance operator (strategy %u)", (unsigned)strat)));
            ScanKeyData okey;
            ScanKeyEntryInitialize(&okey, SK_ORDER_BY, 1, strat, geom_oid, InvalidOid,
                get_opcode(dist_op), qdatum);
            sc->slot = table_slot_create(sc->part, NULL);
            sc->scan = index_beginscan(sc->part, sc->idx, snap, NULL, 0, 1);
            index_rescan(sc->scan, NULL, 0, &okey, 1);
            knn_advance_partition(sc, query, uquery, angular, min_tier, has_max_tier, max_tier,
                                  tprobes, ntprobes, use_tprobes, has_mask_filter, req_mask, forbid_mask,
                                  exclude_id, top, &found, k, proof);
            if (sc->active) active_count++;
        }

        while (active_count > 0) {
            CHECK_FOR_INTERRUPTS();
            int best_p = -1;
            for (int p = 0; p < nparts; p++) {
                if (!scans[p].active) continue;
                if (best_p < 0 || (!isnan(scans[p].bound) && (isnan(scans[best_p].bound) || scans[p].bound < scans[best_p].bound)))
                    best_p = p;
            }
            if (best_p < 0) break;
            if (found >= k && (isnan(scans[best_p].bound) || scans[best_p].bound > top[k - 1].distance))
                break;
            knn_advance_partition(&scans[best_p], query, uquery, angular, min_tier, has_max_tier, max_tier,
                                  tprobes, ntprobes, use_tprobes, has_mask_filter, req_mask, forbid_mask,
                                  exclude_id, top, &found, k, proof);
            if (!scans[best_p].active) active_count--;
        }
        }
    } PG_FINALLY(); {
        tier_probes_close(tprobes, ntprobes);
        for (int p = 0; p < nparts; p++) {
            if (scans[p].scan) index_endscan(scans[p].scan);
            if (scans[p].slot) ExecDropSingleTupleTableSlot(scans[p].slot);
            if (scans[p].idx) index_close(scans[p].idx, NoLock);
            if (scans[p].part) table_close(scans[p].part, NoLock);
        }
        pfree(scans);
        pfree(qgeom);
    } PG_END_TRY();

    knn_prove(proof, top, &found, k);
    if (found > 0 && min_tier <= 0 && !has_max_tier) {
        lp_id *hids = palloc((Size)found * sizeof(lp_id));
        int16 *htiers = palloc((Size)found * sizeof(int16));
        for (int i = 0; i < found; i++) hids[i] = top[i].id;
        lp_pg_lookup_entity_tiers(hids, (size_t)found, htiers);
        for (int i = 0; i < found; i++) top[i].tier = htiers[i] >= 0 ? htiers[i] : 0;
        pfree(htiers);
        pfree(hids);
    }

    MemoryContext old = MemoryContextSwitchTo(result_ctx ? result_ctx : CurrentMemoryContext);
    for (int i = 0; i < found; i++) {
        out[i].id = top[i].id;
        out[i].tier = top[i].tier;
        out[i].coord = PointerGetDatum(make_point4d_geom(top[i].p));
        out[i].distance = top[i].distance;
    }
    MemoryContextSwitchTo(old);
    pfree(top);
    return found;
}

int lp_pg_knn4d(const double query[4], int k, bool angular, int16 min_tier, bool has_max_tier, int16 max_tier,
                const lp_id *exclude_id, PgKnnHit *out, MemoryContext result_ctx){
    return lp_pg_knn4d_impl(query, k, angular, min_tier, has_max_tier, max_tier, false, NULL, NULL, exclude_id, out, result_ctx, NULL);
}

int lp_pg_knn4d_scoped_masked(const double query[4], int k, int16 min_tier, bool has_max_tier, int16 max_tier,
                              bool has_mask_filter, const lp_mask256 *req_mask, const lp_mask256 *forbid_mask,
                              const lp_id *exclude_id, const lp_id *witnesses, int nwitnesses, PgKnnHit *out){
    if (!witnesses)
        return lp_pg_knn4d_impl(query, k, false, min_tier, has_max_tier, max_tier,
                                has_mask_filter, req_mask, forbid_mask, exclude_id, out, CurrentMemoryContext, NULL);
    if (!nwitnesses || k <= 0) return 0;
    /* Aim for one result set per proof. Only memory limits the batch,
     * not the number of candidates the index can visit. */
    size_t bytes = Min((size_t)work_mem * 1024, (size_t)MaxAllocSize);
    size_t capacity = Max((size_t)1, bytes / (sizeof(KnnCand) + sizeof(lp_id) + sizeof(bool)));
    KnnProof proof = { .witnesses = witnesses, .nwitnesses = nwitnesses, .window = Min(capacity, (size_t)k) };
    proof.pending = palloc_array(KnnCand, proof.window);
    proof.ids = palloc_array(lp_id, proof.window);
    proof.allowed = palloc_array(bool, proof.window);
    int found = lp_pg_knn4d_impl(query, k, false, min_tier, has_max_tier, max_tier,
                                 has_mask_filter, req_mask, forbid_mask, exclude_id, out, CurrentMemoryContext, &proof);
    pfree(proof.pending); pfree(proof.ids); pfree(proof.allowed);
    return found;
}

int lp_pg_knn4d_scoped(const double query[4], int k, int16 min_tier, bool has_max_tier, int16 max_tier,
                       const lp_id *exclude_id, const lp_id *witnesses, int nwitnesses, PgKnnHit *out){
    return lp_pg_knn4d_scoped_masked(query, k, min_tier, has_max_tier, max_tier, false, NULL, NULL,
                                     exclude_id, witnesses, nwitnesses, out);
}

static bool bits_array_to_mask256(ArrayType *a, lp_mask256 *out){
    lp_mask256_zero(out);
    if (!a) return false;
    Datum *v; bool *nulls; int c;
    deconstruct_array(a, INT2OID, 2, true, TYPALIGN_SHORT, &v, &nulls, &c);
    bool any = false;
    for (int i = 0; i < c; i++) {
        if (nulls[i]) ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED), errmsg("laplace_knn4d_masked: bit array cannot contain nulls")));
        int16 b = DatumGetInt16(v[i]);
        if (b < 0 || b >= LP_MASK256_BITS)
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("laplace_knn4d_masked: bit %d out of range 0..255", (int)b)));
        lp_mask256_set_bit(out, (uint32)b);
        any = true;
    }
    return any;
}

PG_FUNCTION_INFO_V1(laplace_knn4d_masked);
Datum laplace_knn4d_masked(PG_FUNCTION_ARGS){
    TupleDesc descriptor;
    Tuplestorestate *output = set_begin(fcinfo, "laplace_knn4d_masked", &descriptor);
    if (PG_ARGISNULL(0)) return (Datum)0;
    const double *q = point_of(PG_GETARG_DATUM(0));
    int32 k = PG_ARGISNULL(1) ? 16 : PG_GETARG_INT32(1);
    bool angular = PG_ARGISNULL(2) ? false : PG_GETARG_BOOL(2);
    int16 min_tier = PG_ARGISNULL(3) ? 1 : PG_GETARG_INT16(3);
    bool has_max_tier = (PG_NARGS() > 4 && !PG_ARGISNULL(4));
    int16 max_tier = has_max_tier ? PG_GETARG_INT16(4) : 0;
    lp_mask256 req_m, forbid_m;
    bool has_req = (PG_NARGS() > 5 && !PG_ARGISNULL(5)) ? bits_array_to_mask256(PG_GETARG_ARRAYTYPE_P(5), &req_m) : (lp_mask256_zero(&req_m), false);
    bool has_forbid = (PG_NARGS() > 6 && !PG_ARGISNULL(6)) ? bits_array_to_mask256(PG_GETARG_ARRAYTYPE_P(6), &forbid_m) : (lp_mask256_zero(&forbid_m), false);
    if (k < 0) ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("laplace_knn4d_masked: k must be non-negative")));
    if (k == 0 || (has_max_tier && min_tier > max_tier)) return (Datum)0;
    PgKnnHit *hits = palloc((Size)k * sizeof(*hits));
    int found = lp_pg_knn4d_impl(q, k, angular, min_tier, has_max_tier, max_tier,
                                 has_req || has_forbid, &req_m, &forbid_m, NULL, hits, CurrentMemoryContext, NULL);
    for (int i = 0; i < found; i++) {
        Datum v[5] = {
            Int64GetDatum((int64)i + 1),
            id_datum(&hits[i].id),
            Int16GetDatum(hits[i].tier),
            hits[i].coord,
            Float8GetDatum(hits[i].distance)
        };
        bool nl[5] = {false, false, false, false, false};
        set_put(fcinfo, output, descriptor, v, nl);
        pfree(DatumGetPointer(v[1]));
        pfree(DatumGetPointer(v[3]));
    }
    pfree(hits);
    return (Datum)0;
}

PG_FUNCTION_INFO_V1(laplace_knn4d);
Datum laplace_knn4d(PG_FUNCTION_ARGS){
    TupleDesc descriptor;
    Tuplestorestate *output = set_begin(fcinfo, "laplace_knn4d", &descriptor);
    if (PG_ARGISNULL(0)) return (Datum)0;
    const double *q = point_of(PG_GETARG_DATUM(0));
    int32 k = PG_ARGISNULL(1) ? 16 : PG_GETARG_INT32(1);
    bool angular = PG_ARGISNULL(2) ? false : PG_GETARG_BOOL(2);
    int16 min_tier = PG_ARGISNULL(3) ? 0 : PG_GETARG_INT16(3);
    bool has_max_tier = (PG_NARGS() > 4 && !PG_ARGISNULL(4));
    int16 max_tier = has_max_tier ? PG_GETARG_INT16(4) : 0;
    lp_id excl;
    const lp_id *exclude_id = NULL;
    if (PG_NARGS() > 5 && !PG_ARGISNULL(5)) {
        memcpy(excl.b, PG_GETARG_POINTER(5), sizeof(lp_id));
        exclude_id = &excl;
    }
    if (k < 0) ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("laplace_knn4d: k must be non-negative")));
    if (k == 0 || (has_max_tier && min_tier > max_tier)) return (Datum)0;
    PgKnnHit *hits = palloc((Size)k * sizeof(*hits));
    int found = lp_pg_knn4d(q, k, angular, min_tier, has_max_tier, max_tier, exclude_id, hits, CurrentMemoryContext);
    for (int i = 0; i < found; i++) {
        Datum v[5] = {
            Int64GetDatum((int64)i + 1),
            id_datum(&hits[i].id),
            Int16GetDatum(hits[i].tier),
            hits[i].coord,
            Float8GetDatum(hits[i].distance)
        };
        bool nl[5] = {false, false, false, false, false};
        set_put(fcinfo, output, descriptor, v, nl);
        pfree(DatumGetPointer(v[1]));
        pfree(DatumGetPointer(v[3]));
    }
    pfree(hits);
    return (Datum)0;
}

