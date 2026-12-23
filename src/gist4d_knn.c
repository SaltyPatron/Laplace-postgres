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
            pr->a_tier = get_attnum(p_parts[i], "tier");
            pr->a_mask = get_attnum(p_parts[i], "mask");
            pr->mask_type = (pr->a_mask != InvalidAttrNumber) ? get_atttype(p_parts[i], pr->a_mask) : InvalidOid;
            pr->ent_type = ent_type;
            pr->eq_proc = get_opcode(eq_op);
            pr->eq_coll = idx->rd_indcollation[0];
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
        if (index_getnext_slot(pr->scan, ForwardScanDirection, pr->slot)) {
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

static int lp_pg_knn4d_impl(const double query[4], int k, bool angular, int16 min_tier, bool has_max_tier, int16 max_tier,
                            bool has_mask_filter, const lp_mask256 *req_mask, const lp_mask256 *forbid_mask,
                            const lp_id *exclude_id, PgKnnHit *out, MemoryContext result_ctx, KnnProof *proof){
    if (k <= 0 || (has_max_tier && min_tier > max_tier)) return 0;
    Oid target = lp_pg_relation("entity");
    const char *selected[] = {"id", "coord"};
    const char *column;
    Relation parent = lp_pg_read_parent(target, &column, selected, 2);
    Oid geom_oid = get_atttype(target, get_attnum(target, "coord"));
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
        if (min_tier > 0 || has_mask_filter)
            use_tprobes = tier_probes_open(min_tier > 0 ? min_tier : 1, has_max_tier, max_tier, snap, &tprobes, &ntprobes);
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

int lp_pg_knn4d_scoped(const double query[4], int k, int16 min_tier, bool has_max_tier, int16 max_tier,
                       const lp_id *exclude_id, const lp_id *witnesses, int nwitnesses, PgKnnHit *out){
    if (!witnesses)
        return lp_pg_knn4d(query,k,false,min_tier,has_max_tier,max_tier,exclude_id,out,CurrentMemoryContext);
    if (!nwitnesses || k<=0) return 0;
    /* Aim for one result set per proof. Only memory limits the batch,
     * not the number of candidates the index can visit. */
    size_t bytes=Min((size_t)work_mem*1024,(size_t)MaxAllocSize);
    size_t capacity=Max((size_t)1,bytes/(sizeof(KnnCand)+sizeof(lp_id)+sizeof(bool)));
    KnnProof proof={.witnesses=witnesses,.nwitnesses=nwitnesses,.window=Min(capacity,(size_t)k)};
    proof.pending=palloc_array(KnnCand,proof.window);
    proof.ids=palloc_array(lp_id,proof.window);
    proof.allowed=palloc_array(bool,proof.window);
    int found=lp_pg_knn4d_impl(query,k,false,min_tier,has_max_tier,max_tier,false,NULL,NULL,
                               exclude_id,out,CurrentMemoryContext,&proof);
    pfree(proof.pending); pfree(proof.ids); pfree(proof.allowed);
    return found;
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

