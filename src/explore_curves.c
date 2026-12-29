/* Zero-SPI Native C 4D curve/neighbor and matchup contrast operators. */
#include "pg_core.h"
#include "geo.h"
#include "catalog/pg_type.h"
#include "lib/stringinfo.h"
#include "utils/builtins.h"
#include <math.h>
#include <string.h>

static inline double exp_conf2(double rating, double dev, double vol)
{
    lp_rating r = { rating, dev, vol };
    return lp_confidence(&r, 2.0);
}

/* ---------------------------------------------------------------- 4. 4D Curves & Neighbors */

typedef struct {
    lp_id *children;
    size_t n;
} ExpCurvePath;

typedef struct {
    lp_idmap *pmap;
    lp_idmap *child_set;
    MemoryContext ctx;
} ExpCurvePathCtx;

static void exp_curve_path_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    (void)mask;
    ExpCurvePathCtx *c = (ExpCurvePathCtx *)ctx;
    if (!path) return;
    ScopedGeo g = geo_of(path);
    size_t count = lp_path_len(g.p);
    if (!count) return;
    if (count > MaxAllocSize / (sizeof(double) * 4))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                        errmsg("Curve exceeds PostgreSQL's allocation limit")));
    ExpCurvePath *ep = (ExpCurvePath *)lp_idmap_get(c->pmap, id, NULL);
    ep->children = MemoryContextAlloc(c->ctx, sizeof(lp_id) * count);
    ep->n = lp_path_expand(g.p, ep->children, count);
    for (size_t i = 0; i < g.p.n; i++) {
        lp_id child = lp_path_id(g.p, i);
        lp_idmap_put(c->child_set, &child, NULL);
    }
}

static size_t build_real_curve4d(const lp_id *entity, lp_idmap *pmap, lp_idmap *cmap,
                                 MemoryContext ctx, double **out_pts)
{
    const ExpCurvePath *ep = lp_idmap_lookup(pmap, entity);
    size_t count = ep ? ep->n : 1;
    double *pts = MemoryContextAlloc(ctx, sizeof(double) * 4 * count);
    if (!lp_pg_curve_points(cmap, ep ? ep->children : entity, count, pts)) {
        pfree(pts);
        *out_pts = NULL;
        return 0;
    }
    *out_pts = pts;
    return count;
}

PG_FUNCTION_INFO_V1(laplace_neighbors4d);
Datum laplace_neighbors4d(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_neighbors4d", &td);

    bool has_anchor_id = !PG_ARGISNULL(0);
    lp_id anchor_id = { { 0 } };
    if (has_anchor_id) {
        bytea *ab = PG_GETARG_BYTEA_PP(0);
        if (VARSIZE_ANY_EXHDR(ab) != sizeof(lp_id))
            ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                            errmsg("laplace_neighbors4d: anchor_id must be 16 bytes")));
        memcpy(anchor_id.b, VARDATA_ANY(ab), sizeof(lp_id));
    }

    double query_pt[4] = { 0 };
    bool has_explicit_pt = (!PG_ARGISNULL(1) && !PG_ARGISNULL(2) && !PG_ARGISNULL(3) && !PG_ARGISNULL(4));
    if (has_explicit_pt) {
        query_pt[0] = PG_GETARG_FLOAT8(1);
        query_pt[1] = PG_GETARG_FLOAT8(2);
        query_pt[2] = PG_GETARG_FLOAT8(3);
        query_pt[3] = PG_GETARG_FLOAT8(4);
    }

    double *explicit_traj = NULL;
    size_t n_explicit_traj = 0;
    if (PG_NARGS() > 5 && !PG_ARGISNULL(5)) {
        ArrayType *ta = PG_GETARG_ARRAYTYPE_P(5);
        Datum *elems = NULL; bool *nulls = NULL; int nt = 0;
        deconstruct_array(ta, FLOAT8OID, sizeof(float8), FLOAT8PASSBYVAL, TYPALIGN_DOUBLE, &elems, &nulls, &nt);
        if (nt >= 4 && (nt % 4) == 0) {
            n_explicit_traj = (size_t)(nt / 4);
            explicit_traj = (double *)palloc(sizeof(double) * (Size)nt);
            for (int i = 0; i < nt; i++)
                explicit_traj[i] = nulls[i] ? 0.0 : DatumGetFloat8(elems[i]);
        }
        if (elems) pfree(elems);
        if (nulls) pfree(nulls);
    }

    int32 geo_k = (PG_NARGS() > 6 && !PG_ARGISNULL(6)) ? PG_GETARG_INT32(6) : 16;
    int32 frechet_k = (PG_NARGS() > 7 && !PG_ARGISNULL(7)) ? PG_GETARG_INT32(7) : 16;
    double frechet_max = (PG_NARGS() > 8 && !PG_ARGISNULL(8)) ? PG_GETARG_FLOAT8(8) : 1e9;
    int32 max_text = (PG_NARGS() > 9 && !PG_ARGISNULL(9)) ? PG_GETARG_INT32(9) : 160;
    if (geo_k < 1) geo_k = 1;
    if (geo_k > 256) geo_k = 256;
    if (frechet_k < 0) frechet_k = 0;

    MemoryContext nctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_neighbors4d", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *pmap = lp_idmap_sized(sizeof(ExpCurvePath));
    lp_idmap *cmap = lp_idmap_sized(sizeof(PgCoord4));
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY();
    {
        if (has_anchor_id && !has_explicit_pt) {
            lp_idmap_put(cmap, &anchor_id, NULL);
            lp_pg_coords_load(cmap);
            const PgCoord4 *ac = lp_idmap_lookup(cmap, &anchor_id);
            if (ac && ac->has) {
                memcpy(query_pt, ac->x, sizeof(query_pt));
                has_explicit_pt = true;
            }
        }

        if (has_explicit_pt) {
            PgKnnHit *hits = (PgKnnHit *)MemoryContextAllocZero(nctx, sizeof(PgKnnHit) * (Size)geo_k);
            int nhits = lp_pg_knn4d(query_pt, geo_k, false, 0, false, 0,
                                    has_anchor_id ? &anchor_id : NULL, hits, nctx);
            if (nhits > 0) {
                lp_vec(lp_id) curve_ents = { 0 };
                if (has_anchor_id && !explicit_traj) {
                    lp_push(&curve_ents, anchor_id);
                    lp_idmap_put(cmap, &anchor_id, NULL);
                }
                int fcap = frechet_k < nhits ? frechet_k : nhits;
                for (int i = 0; i < nhits; i++) {
                    lp_idmap_put(cmap, &hits[i].id, NULL);
                    if (i < fcap) lp_push(&curve_ents, hits[i].id);
                }

                if (curve_ents.n > 0) {
                    ExpCurvePathCtx epc = { pmap, cmap, nctx };
                    lp_pg_lookup_paths(curve_ents.v, curve_ents.n, false, exp_curve_path_visit, &epc);
                }
                lp_vec_free(&curve_ents);

                if (lp_idmap_count(cmap) > 0)
                    lp_pg_coords_load(cmap);

                lp_id *hids = (lp_id *)palloc(sizeof(lp_id) * (Size)nhits);
                for (int i = 0; i < nhits; i++) hids[i] = hits[i].id;
                lp_pg_realize_labels_map(hids, (size_t)nhits, max_text, false, nctx, lmap);
                pfree(hids);

                double *src_curve = explicit_traj;
                size_t n_src_curve = n_explicit_traj;
                if (!src_curve && has_anchor_id)
                    n_src_curve = build_real_curve4d(&anchor_id, pmap, cmap, nctx, &src_curve);

                for (int i = 0; i < nhits; i++) {
                    double hx = 0, hy = 0, hz = 0, hm = 0;
                    if (hits[i].coord) {
                        ScopedGeo g = geo_of(hits[i].coord);
                        if (g.p.n >= 1) {
                            double pts[4]; memcpy(pts, g.p.v, sizeof(pts));
                            hx = pts[0]; hy = pts[1]; hz = pts[2]; hm = pts[3];
                        }
                    } else {
                        const PgCoord4 *ec = (const PgCoord4 *)lp_idmap_lookup(cmap, &hits[i].id);
                        if (ec && ec->has) { hx = ec->x[0]; hy = ec->x[1]; hz = ec->x[2]; hm = ec->x[3]; }
                    }
                    double rad = sqrt(hx * hx + hy * hy + hz * hz + hm * hm);

                    bool has_fr = false;
                    double fr_val = 0.0;
                    if (src_curve && n_src_curve > 0 && i < fcap) {
                        double * nb_curve = NULL;
                        size_t n_nb_curve = build_real_curve4d(&hits[i].id, pmap, cmap, nctx, &nb_curve);
                        if (nb_curve && n_nb_curve > 0) {
                            fr_val = lp_frechet4(src_curve, n_src_curve, nb_curve, n_nb_curve);
                            has_fr = true;
                        }
                    }
                    if (has_fr && fr_val > frechet_max) continue;

                    const char *axis_s = (explicit_traj && has_fr) ? "shape" : "geodesic";
                    text *t_axis = cstring_to_text(axis_s);
                    bytea *b_id = bytes_datum(hits[i].id.b, sizeof(lp_id));
                    const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(lmap, &hits[i].id);
                    text *t_lbl = (le && !le->is_hex && le->text && le->len > 0)
                                ? cstring_to_text_with_len(le->text, le->len) : NULL;

                    Datum v[11] = {
                        PointerGetDatum(t_axis),
                        PointerGetDatum(b_id),
                        t_lbl ? PointerGetDatum(t_lbl) : (Datum)0,
                        Int16GetDatum(hits[i].tier),
                        Float8GetDatum(hits[i].distance),
                        has_fr ? Float8GetDatum(fr_val) : (Datum)0,
                        Float8GetDatum(hx),
                        Float8GetDatum(hy),
                        Float8GetDatum(hz),
                        Float8GetDatum(hm),
                        Float8GetDatum(rad)
                    };
                    bool nl[11] = { false, false, (t_lbl == NULL), false, false, !has_fr, false, false, false, false, false };
                    set_put(fcinfo, ts, td, v, nl);
                    pfree(t_axis); pfree(b_id);
                    if (t_lbl) pfree(t_lbl);
                }
            }
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(lmap);
        lp_idmap_free(cmap);
        lp_idmap_free(pmap);
        MemoryContextDelete(nctx);
        if (explicit_traj) pfree(explicit_traj);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(laplace_compare_curves4d);
Datum laplace_compare_curves4d(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_compare_curves4d", &td);
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1)) PG_RETURN_NULL();
    bool labeled=PG_NARGS()>2;
    if (td->natts!=(labeled ? 11 : 9))
        ereport(ERROR,(errmsg("curve result does not match its input signature")));
    int32 max_text=labeled && !PG_ARGISNULL(2) ? PG_GETARG_INT32(2) : 0;
    if (max_text<0)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("max_text must be nonnegative")));

    bytea *xb = PG_GETARG_BYTEA_PP(0), *yb = PG_GETARG_BYTEA_PP(1);
    if (VARSIZE_ANY_EXHDR(xb) != sizeof(lp_id) || VARSIZE_ANY_EXHDR(yb) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_compare_curves4d: x_id and y_id must be 16 bytes")));
    lp_id pair[2];
    memcpy(pair[0].b, VARDATA_ANY(xb), sizeof(lp_id));
    memcpy(pair[1].b, VARDATA_ANY(yb), sizeof(lp_id));

    MemoryContext cctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_compare_curves4d", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *pmap = lp_idmap_sized(sizeof(ExpCurvePath));
    lp_idmap *cmap = lp_idmap_sized(sizeof(PgCoord4));
    lp_idmap *labels=labeled ? lp_idmap_sized(sizeof(PgLabelEntry)) : NULL;
    lp_idmap *selected=labeled ? lp_idmap_new() : NULL;

    PG_TRY();
    {
        lp_idmap_put(cmap, &pair[0], NULL);
        lp_idmap_put(cmap, &pair[1], NULL);
        ExpCurvePathCtx epc = { pmap, cmap, cctx };
        lp_pg_lookup_paths(pair, 2, false, exp_curve_path_visit, &epc);
        lp_pg_coords_load(cmap);

        double *ca = NULL, *cb = NULL;
        size_t na = build_real_curve4d(&pair[0], pmap, cmap, cctx, &ca);
        size_t nb = build_real_curve4d(&pair[1], pmap, cmap, cctx, &cb);
        bool both = (na > 0 && nb > 0);
        double fr = both ? lp_frechet4(ca, na, cb, nb) : 0.0;
        double dtw = both ? lp_dtw4(ca, na, cb, nb, NULL) : 0.0;
        double hd = both ? lp_hausdorff4(ca, na, cb, nb) : 0.0;

        const lp_id *children[2];
        for (int s=0;s<2;s++) {
            const ExpCurvePath *path=lp_idmap_lookup(pmap,pair+s);
            children[s]=path ? path->children : pair+s;
            if (labeled)
                for (size_t i=0;i<(s ? nb : na);i++) lp_idmap_put(selected,children[s]+i,NULL);
        }
        if (labeled && lp_idmap_count(selected))
            lp_pg_realize_labels_map(lp_idmap_keys(selected),lp_idmap_count(selected),max_text,false,cctx,labels);
        for (int s = 0; s < 2; s++) {
            const double *pts = (s == 0) ? ca : cb;
            size_t npts = (s == 0) ? na : nb;
            for (size_t i = 0; i < npts; i++) {
                Datum v[11] = {
                    Int32GetDatum(s + 1),
                    Int32GetDatum((int32)(i + 1)),
                    Float8GetDatum(pts[i * 4 + 0]),
                    Float8GetDatum(pts[i * 4 + 1]),
                    Float8GetDatum(pts[i * 4 + 2]),
                    Float8GetDatum(pts[i * 4 + 3]),
                    both ? Float8GetDatum(fr) : (Datum)0,
                    both ? Float8GetDatum(dtw) : (Datum)0,
                    both ? Float8GetDatum(hd) : (Datum)0
                };
                bool nl[11] = { false, false, false, false, false, false, !both, !both, !both, true, true };
                if (labeled) {
                    const lp_id *child=children[s]+i;
                    const PgLabelEntry *label=lp_idmap_lookup(labels,child);
                    v[9]=PointerGetDatum(bytes_datum(child->b,sizeof(lp_id)));
                    nl[9]=false;
                    if (label && label->text) {
                        v[10]=PointerGetDatum(cstring_to_text_with_len(label->text,label->len));
                        nl[10]=false;
                    }
                }
                set_put(fcinfo, ts, td, v, nl);
                if (!nl[9]) pfree(DatumGetPointer(v[9]));
                if (!nl[10]) pfree(DatumGetPointer(v[10]));
            }
        }
    }
    PG_FINALLY();
    {
        if (labels) lp_idmap_free(labels);
        if (selected) lp_idmap_free(selected);
        lp_idmap_free(cmap);
        lp_idmap_free(pmap);
        MemoryContextDelete(cctx);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- 5. Matchup Contrast & Relation Summary */

typedef struct {
    lp_id rel, obj;
    uint8 side_mask; /* 1 = x, 2 = y, 3 = both */
    double conf;
} ContrastItem;

static int cmp_contrast_item(const void *a, const void *b)
{
    const ContrastItem *x = (const ContrastItem *)a, *y = (const ContrastItem *)b;
    int rx = (x->side_mask == 3) ? 1 : 0;
    int ry = (y->side_mask == 3) ? 1 : 0;
    if (rx != ry) return rx > ry ? -1 : 1;
    if (x->conf != y->conf) return x->conf > y->conf ? -1 : 1;
    int c = memcmp(x->rel.b, y->rel.b, sizeof(lp_id));
    return c ? c : memcmp(x->obj.b, y->obj.b, sizeof(lp_id));
}

typedef lp_vec(ContrastItem) ContrastItemVec;

typedef struct {
    lp_id id_member;
    lp_strmap *by_key;
    ContrastItemVec *items;
} ContrastCollect;

static void contrast_claim_hit(const PgClaimHit *hit, void *ctx)
{
    ContrastCollect *c = (ContrastCollect *)ctx;
    if (!hit->path || (hit->i != 1 && hit->i != 2)) return;
    ScopedGeo g = geo_of(hit->path);
    lp_claim_parts claim;
    if (!lp_claim_decode(g.p, &claim)) return;

    lp_id rel = claim.has_relation ? claim.rel : c->id_member;
    lp_id obj = claim.obj;
    uint8 key[32];
    memcpy(key, rel.b, 16);
    memcpy(key + 16, obj.b, 16);

    bool fresh = false;
    size_t slot = lp_strmap_put(c->by_key, key, sizeof(key), &fresh);
    double conf = exp_conf2(hit->rating, hit->deviation, hit->volatility);
    uint8 sm = (hit->i == 1) ? 1u : 2u;

    if (fresh) {
        *(size_t *)lp_strmap_at(c->by_key, slot) = c->items->n;
        ContrastItem ci = { rel, obj, sm, conf };
        lp_push(c->items, ci);
    } else {
        size_t idx = *(size_t *)lp_strmap_at(c->by_key, slot);
        c->items->v[idx].side_mask |= sm;
        if (conf > c->items->v[idx].conf) c->items->v[idx].conf = conf;
    }
}

PG_FUNCTION_INFO_V1(laplace_matchup_contrast);
Datum laplace_matchup_contrast(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_matchup_contrast", &td);
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1)) PG_RETURN_NULL();

    bytea *xb = PG_GETARG_BYTEA_PP(0), *yb = PG_GETARG_BYTEA_PP(1);
    if (VARSIZE_ANY_EXHDR(xb) != sizeof(lp_id) || VARSIZE_ANY_EXHDR(yb) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_matchup_contrast: x_id and y_id must be 16 bytes")));
    lp_id pair[2];
    memcpy(pair[0].b, VARDATA_ANY(xb), sizeof(lp_id));
    memcpy(pair[1].b, VARDATA_ANY(yb), sizeof(lp_id));

    int32 lim = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 32;
    int32 max_text = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_INT32(3) : 160;
    if (lim <= 0) PG_RETURN_NULL();

    MemoryContext cctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_matchup_contrast", ALLOCSET_DEFAULT_SIZES);
    ContrastItemVec items = { 0 };
    lp_strmap *by_key = lp_strmap_sized(sizeof(size_t));
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY();
    {
        lp_id id_mem = { { 0 } };
        lp_text_id(lp_pg_text_context(), "member", 6, &id_mem);
        ContrastCollect col = { id_mem, by_key, &items };
        /* Shared (relation, object) pairs outrank one-sided pairs. Even
         * a low-standing row on the other side can change the winner. */
        lp_pg_claim_windows(pair,2,1,NULL,0,0,contrast_claim_hit,&col);
        if (items.n > 0) {
            if (items.n > 1)
                lp_sort(items.v, items.n, sizeof(ContrastItem), cmp_contrast_item);
            size_t nout = items.n < (size_t)lim ? items.n : (size_t)lim;
            lp_idmap *req = lp_idmap_new();
            for (size_t i = 0; i < nout; i++) {
                lp_idmap_put(req, &items.v[i].rel, NULL);
                lp_idmap_put(req, &items.v[i].obj, NULL);
            }
            lp_pg_realize_labels_map(lp_idmap_keys(req), lp_idmap_count(req), max_text, false, cctx, lmap);
            lp_idmap_free(req);

            for (size_t i = 0; i < nout; i++) {
                const ContrastItem *ci = &items.v[i];
                const char *hstr = (ci->side_mask == 3) ? "both" : ((ci->side_mask == 1) ? "x-only" : "y-only");
                char rhx[33], ohx[33];
                lp_id_hex(&ci->rel, rhx); lp_id_hex(&ci->obj, ohx);
                const PgLabelEntry *rl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &ci->rel);
                const PgLabelEntry *ol = (const PgLabelEntry *)lp_idmap_lookup(lmap, &ci->obj);

                text *t_h = cstring_to_text(hstr);
                text *t_r = (rl && rl->text && rl->len > 0) ? cstring_to_text_with_len(rl->text, rl->len) : cstring_to_text_with_len(rhx, 32);
                text *t_o = (ol && ol->text && ol->len > 0) ? cstring_to_text_with_len(ol->text, ol->len) : cstring_to_text_with_len(ohx, 32);

                Datum v[4] = {
                    PointerGetDatum(t_h), PointerGetDatum(t_r), PointerGetDatum(t_o), Float8GetDatum(ci->conf)
                };
                bool nl[4] = { false, false, false, false };
                set_put(fcinfo, ts, td, v, nl);
                pfree(t_h); pfree(t_r); pfree(t_o);
            }
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(lmap);
        lp_strmap_free(by_key);
        lp_vec_free(&items);
        MemoryContextDelete(cctx);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

