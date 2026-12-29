#include "couple_internal.h"

/* ---------------------------------------------------------------- Gauge-locked spectral eigenmaps & Gram-Schmidt novelty
 * Zero-SPI SQL/C operators backed by Laplace::linalg (lp_eigenmap -> lp_procrustes against S^3/B^4 entity.coord,
 * and lp_gram_schmidt iterative orthogonal residual novelty). */
typedef struct {
    lp_idmap *idx_map;
    double *W;
    int n;
} SpectralClaimCtx;

static void spectral_claim_hit(const PgClaimHit *hit, void *context){
    SpectralClaimCtx *c = context;
    int src = (int)hit->i - 1;
    if (src < 0 || src >= c->n || !hit->path) return;
    ScopedGeo g = geo_of(hit->path);
    if (lp_path_len(g.p) < 2) return;
    lp_rating rt = { hit->rating, hit->deviation, hit->volatility };
    double conf = lp_confidence(&rt, 2.0);
    if (!(conf > 0.0)) return;
    for (size_t k = 0; k < g.p.n; k++) {
        lp_id id = lp_path_id(g.p, k);
        const int *dstp = lp_idmap_lookup(c->idx_map, &id);
        if (!dstp || *dstp == src) continue;
        int dst = *dstp;
        /* Series-parallel conductance union: 1 - (1 - w_old)*(1 - conf) */
        double w_old = c->W[(size_t)src * (size_t)c->n + (size_t)dst];
        /* Preserve the exact update order of an expanded run. */
        double w_new = w_old;
        for (uint32 run = lp_path_run(g.p, k); run; run--) {
            double next = 1.0 - (1.0 - w_new) * (1.0 - conf);
            if (next == w_new) break;
            w_new = next;
        }
        c->W[(size_t)src * (size_t)c->n + (size_t)dst] = w_new;
        c->W[(size_t)dst * (size_t)c->n + (size_t)src] = w_new;
    }
}

PG_FUNCTION_INFO_V1(laplace_spectral_anchors);
Datum laplace_spectral_anchors(PG_FUNCTION_ARGS){
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_spectral_anchors", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();
    int n_in = 0;
    lp_id *raw = ids_of(PG_GETARG_ARRAYTYPE_P(0), &n_in);
    int32 dims = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 4;
    int64 fan = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT64(2) : 512;
    if (dims < 1 || fan < -1) {
        pfree(raw);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_spectral_anchors: dims must be positive and fan must be at least -1")));
    }

    int n = (int)lp_ids_unique(raw, (size_t)n_in);
    /* lp_eigenmap requires two more samples than output dimensions. */
    if (dims > n - 2) {
        pfree(raw);
        PG_RETURN_NULL();
    }

    MemoryContext sctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_spectral_anchors", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *idx_map = lp_idmap_sized(sizeof(int));
    lp_idmap *cmap = lp_idmap_sized(sizeof(PgCoord4));

    PG_TRY(); {
        for (int i = 0; i < n; i++) {
            *(int *)lp_idmap_get(idx_map, &raw[i], NULL) = i;
            lp_idmap_put(cmap, &raw[i], NULL);
        }
        lp_pg_coords_load(cmap);

        if ((size_t)n > MaxAllocSize / sizeof(double) / (size_t)n)
            ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("spectral matrix exceeds PostgreSQL allocation size")));
        double *W = MemoryContextAllocZero(sctx, sizeof(double) * (size_t)n * (size_t)n);
        SpectralClaimCtx cctx = { idx_map, W, n };
        lp_pg_claims_each_direct(raw, n, fan, lp_pg_kind_mask(LP_KIND_CLAIM),
                                 NULL, 0, 0, NULL, 0, 0, NULL, 0, spectral_claim_hit, &cctx);

        /* Also add weak structural co-containment conductance when pairs share observed physicalities */
        Helds ch = { 0 };
        ForwardSegCtx hctx = { &ch, false, sctx };
        lp_pg_holders_direct(raw, n, NULL, 0, true, -1, fan, 2, 0, 0, lp_pg_forward_seg_hit, &hctx);
        int *hit_idx = palloc_array(int, n);
        size_t *seen_at = palloc0_array(size_t, n);
        for (size_t r = 0; r < ch.n; r++) {
            ScopedGeo g = geo_of(ch.v[r].path);
            size_t plen = lp_path_len(g.p);
            if (plen < 2) continue;
            /* A co-containment pair contributes once per path. There can
             * be at most n distinct input IDs, independent of run length. */
            int nh = 0;
            for (size_t k = 0; k < g.p.n; k++) {
                lp_id id = lp_path_id(g.p, k);
                const int *ip = lp_idmap_lookup(idx_map, &id);
                if (!ip || seen_at[*ip] == r + 1) continue;
                seen_at[*ip] = r + 1;
                hit_idx[nh++] = *ip;
            }
            if (nh >= 2) {
                double c_edge = 1.0 / (double)plen;
                for (int a = 0; a < nh; a++) {
                    for (int b = a + 1; b < nh; b++) {
                        int u = hit_idx[a], v = hit_idx[b];
                        double w_old = W[(size_t)u * (size_t)n + (size_t)v];
                        double w_new = 1.0 - (1.0 - w_old) * (1.0 - c_edge);
                        W[(size_t)u * (size_t)n + (size_t)v] = w_new;
                        W[(size_t)v * (size_t)n + (size_t)u] = w_new;
                    }
                }
            }
        }
        pfree(seen_at); pfree(hit_idx);
        lp_vec_free(&ch);

        double *Y = MemoryContextAllocZero(sctx, sizeof(double) * (size_t)n * (size_t)dims);
        double *lambda = MemoryContextAllocZero(sctx, sizeof(double) * (size_t)dims);
        if (lp_eigenmap(W, (size_t)n, (size_t)dims, Y, lambda) == 0) {
            int d4 = Min(dims, 4);
            double *A4 = MemoryContextAllocZero(sctx, sizeof(double) * (size_t)n * (size_t)d4);
            double *B4 = MemoryContextAllocZero(sctx, sizeof(double) * (size_t)n * (size_t)d4);
            for (int i = 0; i < n; i++) {
                const PgCoord4 *c = lp_idmap_lookup(cmap, &raw[i]);
                for (int d = 0; d < d4; d++) {
                    A4[(size_t)i * (size_t)d4 + (size_t)d] = Y[(size_t)i * (size_t)dims + (size_t)d];
                    B4[(size_t)i * (size_t)d4 + (size_t)d] = (c && c->has) ? c->x[d] : 0.0;
                }
            }
            double R[16] = { 0 }, scale = 1.0;
            bool locked = (lp_procrustes(A4, B4, (size_t)n, (size_t)d4, R, &scale) == 0 && isfinite(scale) && scale > 0.0);

            Datum *cdat = MemoryContextAlloc(sctx, sizeof(Datum) * (size_t)dims);
            for (int i = 0; i < n; i++) {
                double shift2 = 0.0;
                for (int d = 0; d < dims; d++) {
                    double val = Y[(size_t)i * (size_t)dims + (size_t)d];
                    if (locked && d < d4) {
                        double rot = 0.0;
                        for (int k = 0; k < d4; k++)
                            rot += A4[(size_t)i * (size_t)d4 + (size_t)k] * R[(size_t)k * (size_t)d4 + (size_t)d];
                        val = scale * rot;
                        double diff = val - B4[(size_t)i * (size_t)d4 + (size_t)d];
                        shift2 += diff * diff;
                    }
                    cdat[d] = Float8GetDatum(val);
                }
                ArrayType *carr = construct_array_builtin(cdat, dims, FLOAT8OID);
                Datum row[5] = {
                    Int32GetDatum(i + 1),
                    id_datum(&raw[i]),
                    Float8GetDatum(lambda[0] < 0.0 ? 0.0 : lambda[0]),
                    PointerGetDatum(carr),
                    Float8GetDatum(sqrt(shift2))
                };
                bool nl[5] = { false, false, false, false, false };
                set_put(fcinfo, ts, td, row, nl);
                pfree(DatumGetPointer(row[1]));
                pfree(carr);
            }
        }
    } PG_FINALLY(); {
        lp_idmap_free(cmap);
        lp_idmap_free(idx_map);
        MemoryContextDelete(sctx);
        pfree(raw);
    } PG_END_TRY();
    PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(laplace_gram_schmidt_novelty);
Datum laplace_gram_schmidt_novelty(PG_FUNCTION_ARGS){
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_gram_schmidt_novelty", &td);
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1)) PG_RETURN_NULL();
    ArrayType *arr = PG_GETARG_ARRAYTYPE_P(0);
    int32 dim = PG_GETARG_INT32(1);
    if (dim <= 0 || dim > 4096)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_gram_schmidt_novelty: dim must be between 1 and 4096")));
    Datum *elems = NULL;
    bool *nulls = NULL;
    int nelems = 0;
    deconstruct_array_builtin(arr, FLOAT8OID, &elems, &nulls, &nelems);
    if (nelems == 0) PG_RETURN_NULL();
    if (nelems % dim != 0)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_gram_schmidt_novelty: flat vector length %d is not a multiple of dim %d", nelems, dim)));
    int m = nelems / dim;
    for (int i = 0; i < nelems; i++) {
        if (nulls[i] || !isfinite(DatumGetFloat8(elems[i])))
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("laplace_gram_schmidt_novelty: vector elements must be finite non-null floats")));
    }

    double *Q = palloc0(sizeof(double) * (size_t)dim * (size_t)dim);
    double *work = palloc0(sizeof(double) * (size_t)dim * (size_t)dim);
    double *rvec = palloc(sizeof(double) * (size_t)dim);
    Datum *bdat = palloc(sizeof(Datum) * (size_t)dim);
    int rank = 0;

    for (int i = 0; i < m; i++) {
        for (int d = 0; d < dim; d++)
            rvec[d] = DatumGetFloat8(elems[i * dim + d]);
        /* Project out existing Householder-QR basis Q[0..rank-1] */
        for (int j = 0; j < rank; j++) {
            const double *qj = Q + (size_t)j * (size_t)dim;
            double dot = 0.0;
            for (int d = 0; d < dim; d++) dot += qj[d] * rvec[d];
            for (int d = 0; d < dim; d++) rvec[d] -= dot * qj[d];
        }
        double norm2 = 0.0;
        for (int d = 0; d < dim; d++) norm2 += rvec[d] * rvec[d];
        double resid = sqrt(norm2);

        if (resid > 1e-12 && rank < dim) {
            memcpy(Q + (size_t)rank * (size_t)dim, rvec, sizeof(double) * (size_t)dim);
            memcpy(work, Q, sizeof(double) * (size_t)(rank + 1) * (size_t)dim);
            if (lp_gram_schmidt(work, (size_t)(rank + 1), (size_t)dim) == 0) {
                memcpy(Q, work, sizeof(double) * (size_t)(rank + 1) * (size_t)dim);
                for (int d = 0; d < dim; d++)
                    bdat[d] = Float8GetDatum(Q[(size_t)rank * (size_t)dim + (size_t)d]);
                rank++;
            } else {
                for (int d = 0; d < dim; d++) bdat[d] = Float8GetDatum(0.0);
                resid = 0.0;
            }
        } else {
            for (int d = 0; d < dim; d++) bdat[d] = Float8GetDatum(0.0);
            if (resid <= 1e-12) resid = 0.0;
        }

        ArrayType *barr = construct_array_builtin(bdat, dim, FLOAT8OID);
        Datum row[3] = {
            Int32GetDatum(i + 1),
            Float8GetDatum(resid),
            PointerGetDatum(barr)
        };
        bool nl[3] = { false, false, false };
        set_put(fcinfo, ts, td, row, nl);
        pfree(barr);
    }

    pfree(bdat);
    pfree(rvec);
    pfree(work);
    pfree(Q);
    PG_RETURN_NULL();
}
