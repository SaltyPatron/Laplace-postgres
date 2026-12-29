#include "gist4d_select.h"
#include "gist4d_internal.h"
#include "frontier_gin_internal.h"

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
    AttrNumber a_id, a_coord, a_mask;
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

/* Only fully qualified candidates may establish a stopping distance.
 * Delaying verification until a batch fills can only loosen the bound. */
typedef struct {
    PgWitnessBatch *proofs;
    KnnCand *pending;
    lp_id *ids;
    bool *allowed;
    PgTierBatch *batch;
    size_t n, window;
} KnnProof;

static void knn_prove(KnnProof *proof, KnnCand *top, int *count, int k,bool more)
{
    if (!proof || !proof->n) return;
    PgTierBatch *batch = proof->batch;
    lp_pg_tier_batch_match(batch, proof->n);
    size_t n = 0;
    for (size_t i = 0; i < proof->n; i++) {
        if (!batch->defer) {
            if (batch->tiers[i] < 0) continue;
            proof->pending[i].tier = batch->tiers[i];
        }
        proof->pending[n] = proof->pending[i];
        if (proof->proofs) proof->ids[n] = proof->pending[i].id;
        n++;
    }
    if (n && proof->proofs)
        lp_pg_filter_witness_batch(proof->proofs,proof->ids,n,proof->allowed,more);
    for (size_t i = 0; i < n; i++)
        if (!proof->proofs || proof->allowed[i]) knn_insert_topk(top, count, k, &proof->pending[i]);
    proof->n = 0;
    proof->window = Min(batch->capacity, 2 * proof->window);
}

static void knn_advance_partition(KnnPartScan *sc, const double query[4], const double uquery[4],
                                  bool angular, PgTierBatch *batch, const lp_id *exclude_id,
                                  KnnCand *top, int *count, int k, KnnProof *proof)
{
    if (!index_getnext_slot(sc->scan, ForwardScanDirection, sc->slot)) {
        sc->active = false;
        return;
    }
    CHECK_FOR_INTERRUPTS();
    bool ni, nc;
    Datum di = slot_getattr(sc->slot, sc->a_id, &ni);
    Datum dc = slot_getattr(sc->slot, sc->a_coord, &nc);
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
    const lp_id *id = (const lp_id *)DatumGetPointer(di);
    if ((!exclude_id || !lp_id_eq(id, exclude_id)) && !isnan(dist) &&
        (*count < k || dist <= top[k - 1].distance) && lp_pg_entity_eligible(batch, sc->slot, sc->a_mask)) {
        KnnCand cand = {.id = *id, .tier = -1, .distance = dist};
        memcpy(cand.p, cp, sizeof(cand.p));
        if (proof) {
            batch->keys[proof->n].id = cand.id;
            proof->pending[proof->n++] = cand;
            if (proof->n == proof->window) knn_prove(proof, top, count, k,true);
        } else knn_insert_topk(top, count, k, &cand);
    }
    ExecClearTuple(sc->slot);
    sc->bound = isnan(bound) ? dist : bound;
    sc->active = !isnan(sc->bound) && (*count < k || sc->bound <= top[k - 1].distance);
}

/* Exact Euclidean 4D kNN fast path over entity_hilbert + lp_hilbert4_ball_ranges:
 * Phase A seeds k upper + k lower Hilbert neighbors to
 * obtain a proven exact upper bound R on the k-th nearest neighbor distance.
 * Phase B covers B^4 intersect Ball(query, R) using lp_hilbert4_ball_ranges
 * and verifies all points inside the cover via B-tree range scans. Entity
 * masks require the entity tuple, otherwise the seek can be index-only.
 * Returns true if exact kNN completed; returns false (leaving top[] seeded with
 * tight radius R) if the Hilbert ball exceeds the scan cap so GiST finishes cleanly. */
static bool knn4d_try_hilbert_ball(Oid hilb_parent_idx, const Oid *parts, int nparts, Snapshot snap,
                                   const double query[4], int k, PgTierBatch *batch,
                                   const lp_id *exclude_id, KnnCand *top, int *found_out){
    enum { HILB_SEED_SCAN_CAP = 2048, HILB_BALL_SCAN_CAP = 16384, HILB_RANGE_CAP = 64 };
    lp_coord qcoord;
    lp_coord_trunc(query, &qcoord);
    if (!lp_coord_inside(&qcoord)) return false;
    int64 anchor_key = (int64)lp_hilbert_key(lp_hilbert4(&qcoord));

    HilbPartHandle *handles = palloc0((Size)nparts * sizeof(*handles));
    HilbertNeighbor *upper = palloc((Size)k * sizeof(*upper));
    HilbertNeighbor *lower = palloc((Size)k * sizeof(*lower));
    int n_upper = 0, n_lower = 0;
    size_t seed_budget = HILB_SEED_SCAN_CAP + 1;
    bool completed = false;
    lp_idmap *seen = lp_idmap_new();
    lp_vec(HilbertNeighbor) ball = {0};

    PG_TRY(); {
        for (int p = 0; p < nparts; p++) {
            HilbPartHandle *h = &handles[p];
            Relation part = table_open(parts[p], AccessShareLock);
            Oid ioid = index_get_partition(part, hilb_parent_idx);
            if (!OidIsValid(ioid)) ereport(ERROR, (errmsg("laplace_knn4d: missing Hilbert partition index")));
            Relation idx = index_open(ioid, AccessShareLock);
            lp_pg_hilbert_open(h, part, idx, batch);
            if (idx->rd_rel->relam != BTREE_AM_OID || !idx->rd_index->indisvalid ||
                idx->rd_index->indnkeyatts < 2 || idx->rd_index->indkey.values[0] != h->a_hilb ||
                idx->rd_index->indkey.values[1] != h->a_id)
                ereport(ERROR, (errmsg("laplace_knn4d: invalid Hilbert partition index")));
            if (!lp_pg_hilbert_seek(h, snap, anchor_key, BTGreaterEqualStrategyNumber, exclude_id,
                                     upper, &n_upper, k, batch, &seed_budget) ||
                !lp_pg_hilbert_seek(h, snap, anchor_key, BTLessStrategyNumber, exclude_id,
                                     lower, &n_lower, k, batch, &seed_budget))
                goto cleanup_hilb;
        }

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

        size_t cover_budget = HILB_BALL_SCAN_CAP + 1;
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
                HilbertNeighbor cand;
                while (lp_pg_hilbert_next(h, ForwardScanDirection, batch, &cover_budget, &cand)) {
                    if (exclude_id && lp_id_eq(&cand.id, exclude_id)) continue;
                    bool fresh = false;
                    lp_idmap_put(seen, &cand.id, &fresh);
                    if (fresh) lp_push(&ball, cand);
                }
                overflow = cover_budget == 0;
            }
            index_endscan(h->scan);
            h->scan = NULL;
        }

        if (!overflow) {
            if (!batch->defer) {
                size_t kept = 0;
                for (size_t start = 0; start < ball.n; start += batch->capacity) {
                    size_t n = Min(batch->capacity, ball.n - start);
                    for (size_t i = 0; i < n; i++) batch->keys[i].id = ball.v[start + i].id;
                    lp_pg_tier_batch_match(batch, n);
                    for (size_t i = 0; i < n; i++) {
                        if (batch->tiers[i] < 0) continue;
                        ball.v[start + i].tier = batch->tiers[i];
                        ball.v[kept++] = ball.v[start + i];
                    }
                }
                ball.n = kept;
            }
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
        for (int p = 0; p < nparts; p++) lp_pg_hilbert_close(&handles[p]);
        pfree(handles);
    } PG_END_TRY();
    return completed;
}

static int lp_pg_knn4d_impl(const double query[4], int k, bool angular, int16 min_tier, bool has_max_tier, int16 max_tier,
                            bool has_mask_filter, const lp_mask256 *req_mask, const lp_mask256 *forbid_mask,
                            const lp_id *exclude_id, PgKnnHit *out, MemoryContext result_ctx, KnnProof *proof){
    if (k <= 0 || (has_max_tier && min_tier > max_tier)) return 0;
    PgTierBatch batch;
    lp_pg_tier_batch_open(&batch, min_tier, has_max_tier ? max_tier : -1, k,
                          has_mask_filter ? req_mask : NULL, has_mask_filter ? forbid_mask : NULL);
    if (batch.impossible || (has_max_tier && max_tier == 0 && batch.masked)) {
        lp_pg_tier_batch_close(&batch);
        return 0;
    }
    Oid target = lp_pg_relation("entity");
    const char *selected[] = {"id", "coord", "mask"};
    const char *column;
    Relation parent = lp_pg_read_parent(target, &column, selected, lp_pg_needs_entity_mask(&batch) ? 3 : 2);
    Oid geom_oid = get_atttype(target, get_attnum(target, "coord"));
    bool atom_only = (has_max_tier && max_tier == 0 && !batch.masked);
    Oid hilb_parent_idx = !angular ? get_relname_relid(atom_only ? "entity_atom_hilbert" : "entity_hilbert", RelationGetNamespace(parent)) : InvalidOid;
    table_close(parent, NoLock);

    const Oid *parts = NULL, *aux = NULL;
    int nparts = lp_pg_canonical_partitions("entity", &parts, NULL, &aux, NULL);

    bytea *qgeom = make_point4d_geom(query);
    Datum qdatum = PointerGetDatum(qgeom);
    double uquery[4];
    if (angular) direction_of(query, uquery);
    if (angular && isnan(uquery[0])) { pfree(qgeom); lp_pg_tier_batch_close(&batch); return 0; }

    KnnPartScan *scans = palloc0((Size)nparts * sizeof(*scans));
    KnnCand *top = palloc((Size)k * sizeof(*top));
    int found = 0;
    Snapshot snap = GetActiveSnapshot();
    int active_count = 0;
    KnnProof local = {0};
    bool scoped = proof != NULL;
    if (!proof && !batch.defer) proof = &local;
    if (proof) {
        proof->batch = &batch;
        proof->window = Min(batch.capacity, (size_t)k);
        proof->pending = palloc_array(KnnCand, batch.capacity);
        if (scoped) {
            proof->ids = palloc_array(lp_id, batch.capacity);
            proof->allowed = palloc_array(bool, batch.capacity);
        }
    }

    PG_TRY(); {
        bool hilb_done = false;
        if (!angular && !scoped && OidIsValid(hilb_parent_idx)) {
            hilb_done = knn4d_try_hilbert_ball(hilb_parent_idx, parts, nparts, snap, query, k,
                                               &batch, exclude_id, top, &found);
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
                sc->a_mask = get_attnum(parts[p], "mask");
                Oid dist_op = get_opfamily_member(sc->idx->rd_opfamily[0], geom_oid, geom_oid, strat);
                if (!OidIsValid(dist_op))
                    ereport(ERROR, (errmsg("laplace_knn4d: GiST opfamily missing distance operator (strategy %u)", (unsigned)strat)));
                ScanKeyData okey;
                ScanKeyEntryInitialize(&okey, SK_ORDER_BY, 1, strat, geom_oid, InvalidOid,
                    get_opcode(dist_op), qdatum);
                sc->slot = table_slot_create(sc->part, NULL);
                sc->scan = index_beginscan(sc->part, sc->idx, snap, NULL, 0, 1);
                index_rescan(sc->scan, NULL, 0, &okey, 1);
                knn_advance_partition(sc, query, uquery, angular, &batch, exclude_id, top, &found, k, proof);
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
                knn_advance_partition(&scans[best_p], query, uquery, angular, &batch, exclude_id, top, &found, k, proof);
                if (!scans[best_p].active) active_count--;
            }
        }
        knn_prove(proof, top, &found, k,false);
    } PG_FINALLY(); {
        lp_pg_tier_batch_close(&batch);
        if (proof) {
            pfree(proof->pending);
            if (scoped) { pfree(proof->ids); pfree(proof->allowed); }
        }
        for (int p = 0; p < nparts; p++) {
            if (scans[p].scan) index_endscan(scans[p].scan);
            if (scans[p].slot) ExecDropSingleTupleTableSlot(scans[p].slot);
            if (scans[p].idx) index_close(scans[p].idx, NoLock);
            if (scans[p].part) table_close(scans[p].part, NoLock);
        }
        pfree(scans);
        pfree(qgeom);
    } PG_END_TRY();

    if (found > 0 && batch.defer) {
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
    KnnProof proof = { .proofs=lp_pg_witness_batch(CurrentMemoryContext,witnesses,nwitnesses) };
    int found=lp_pg_knn4d_impl(query, k, false, min_tier, has_max_tier, max_tier,
                             has_mask_filter, req_mask, forbid_mask, exclude_id, out, CurrentMemoryContext, &proof);
    lp_pg_witness_batch_end(proof.proofs);
    return found;
}

int lp_pg_knn4d_scoped(const double query[4], int k, int16 min_tier, bool has_max_tier, int16 max_tier,
                       const lp_id *exclude_id, const lp_id *witnesses, int nwitnesses, PgKnnHit *out){
    return lp_pg_knn4d_scoped_masked(query, k, min_tier, has_max_tier, max_tier, false, NULL, NULL,
                                     exclude_id, witnesses, nwitnesses, out);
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
    bool has_req = (PG_NARGS() > 5 && !PG_ARGISNULL(5)) ? lp_pg_gin_read_mask_bits(PG_GETARG_ARRAYTYPE_P(5), &req_m) : (lp_mask256_zero(&req_m), false);
    bool has_forbid = (PG_NARGS() > 6 && !PG_ARGISNULL(6)) ? lp_pg_gin_read_mask_bits(PG_GETARG_ARRAYTYPE_P(6), &forbid_m) : (lp_mask256_zero(&forbid_m), false);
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

