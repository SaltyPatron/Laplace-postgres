/* 4D GiST on PostGIS geometry POINT ZM: laplace_point4d_ops (ordered by <~>, Euclidean) and laplace_angular4d_ops
 * (ordered by <=>, the angle between directions on S^3; below).
 *
 * Keys are outward-rounded float32 boxes over all four ordinates. Even a leaf can have
 * width. Its lower bound is rechecked with the exact ordering operator on the heap value.
 * A box's Euclidean distance takes, on each axis,
 * the gap from the query to the box (0 inside it), which is no larger than the difference to any point in the box;
 * rounding is monotone, so the bound is never above the exact distance of anything under it.
 *
 * Built sorted (sortsupport): keys in 4D Hilbert order of their centres, so CREATE INDEX writes pages in one pass
 * instead of inserting row by row. */
#include "gist4d_internal.h"


PG_FUNCTION_INFO_V1(laplace_box4d_in);
Datum laplace_box4d_in(PG_FUNCTION_ARGS){
    const char *s = PG_GETARG_CSTRING(0); Box4 *b = palloc(sizeof *b); double lo[4], hi[4]; int used = 0;
    if (sscanf(s, " BOX4D ( %lf %lf %lf %lf , %lf %lf %lf %lf ) %n", &lo[0], &lo[1], &lo[2], &lo[3],
               &hi[0], &hi[1], &hi[2], &hi[3], &used) != 8 || s[used] != '\0')
        ereport(ERROR, (errcode(ERRCODE_INVALID_TEXT_REPRESENTATION), errmsg("laplace_box4d: expected BOX4D(x y z m, x y z m), got \"%s\"", s)));
    for (int d = 0; d < 4; d++) { b->lo[d] = f32_lo(lo[d]); b->hi[d] = f32_hi(hi[d]); }
    PG_RETURN_POINTER(b);
}

PG_FUNCTION_INFO_V1(laplace_box4d_out);
Datum laplace_box4d_out(PG_FUNCTION_ARGS){
    const Box4 *b = (const Box4 *)PG_GETARG_POINTER(0);
    PG_RETURN_CSTRING(psprintf("BOX4D(%.9g %.9g %.9g %.9g,%.9g %.9g %.9g %.9g)",
                               (double)b->lo[0], (double)b->lo[1], (double)b->lo[2], (double)b->lo[3],
                               (double)b->hi[0], (double)b->hi[1], (double)b->hi[2], (double)b->hi[3]));
}

/* ---------------------------------------------------------------- the operator */
PG_FUNCTION_INFO_V1(laplace_point4d_distance);
Datum laplace_point4d_distance(PG_FUNCTION_ARGS){
    PG_RETURN_FLOAT8(lp_distance4(point_of(PG_GETARG_DATUM(0)), point_of(PG_GETARG_DATUM(1))));
}

/* Direction on S^3: the point divided by its length (the length summed in lp_distance4's order). The origin has none:
 * NaN, which orders after every angle. */
/* <=>: the angle between two points' directions, in radians (canonical Native lp_angle4). */
PG_FUNCTION_INFO_V1(laplace_angular4d);
Datum laplace_angular4d(PG_FUNCTION_ARGS){
    PG_RETURN_FLOAT8(lp_angle4(point_of(PG_GETARG_DATUM(0)), point_of(PG_GETARG_DATUM(1))));
}

PG_FUNCTION_INFO_V1(laplace_direction4d_ewkb);
Datum laplace_direction4d_ewkb(PG_FUNCTION_ARGS){
    double u[4]; direction_of(point_of(PG_GETARG_DATUM(0)), u);
    bytea *b = palloc(VARHDRSZ + 37); SET_VARSIZE(b, VARHDRSZ + 37); lp_ewkb_point4(u, (uint8 *)VARDATA(b), 37);
    PG_RETURN_BYTEA_P(b);
}

/* ---------------------------------------------------------------- box arithmetic */
static inline bool box_is_nan(const Box4 *b){ return isnan(b->lo[0]) || isnan(b->hi[0]); }
static inline void box_of_point(Box4 *b, const double p[4]){ for (int d = 0; d < 4; d++) { b->lo[d] = f32_lo(p[d]); b->hi[d] = f32_hi(p[d]); } }
static inline void box_join(Box4 *a, const Box4 *b){
    if (box_is_nan(b)) return;
    if (box_is_nan(a)) { *a = *b; return; }
    for (int d = 0; d < 4; d++) { if (b->lo[d] < a->lo[d]) a->lo[d] = b->lo[d]; if (b->hi[d] > a->hi[d]) a->hi[d] = b->hi[d]; }
}
static inline double box_edges(const Box4 *b){
    if (box_is_nan(b)) return 0.0;
    return (((double)b->hi[0] - (double)b->lo[0]) + ((double)b->hi[1] - (double)b->lo[1]))
         + ((double)b->hi[2] - (double)b->lo[2]) + ((double)b->hi[3] - (double)b->lo[3]);
}
/* The query's distance to the outward-rounded box: guaranteed lower bound on exact lp_distance4. */
static inline double box4_distance(const Box4 *b, const double q[4]){
    if (box_is_nan(b)) return NAN;
    double g[4];
    for (int d = 0; d < 4; d++) {
        double lo = (double)b->lo[d], hi = (double)b->hi[d];
        g[d] = q[d] < lo ? lo - q[d] : q[d] > hi ? q[d] - hi : 0.0;
    }
    return sqrt(((g[0] * g[0] + g[1] * g[1]) + g[2] * g[2]) + g[3] * g[3]);
}
static inline uint64 box_hilbert(const Box4 *b){
    uint32_t g[4];
    for (int d = 0; d < 4; d++)
        g[d] = lp_hilbert4_axis(((double)b->lo[d] + (double)b->hi[d]) * 0.5);
    return lp_hilbert4_grid(g);
}

/* ---------------------------------------------------------------- GiST support */
PG_FUNCTION_INFO_V1(laplace_point4d_gist_compress);
Datum laplace_point4d_gist_compress(PG_FUNCTION_ARGS){
    GISTENTRY *e = (GISTENTRY *)PG_GETARG_POINTER(0);
    if (!e->leafkey) PG_RETURN_POINTER(e);
    GISTENTRY *r = palloc(sizeof *r); Box4 *b = palloc(sizeof *b);
    box_of_point(b, point_of(e->key));
    gistentryinit(*r, PointerGetDatum(b), e->rel, e->page, e->offset, false);
    PG_RETURN_POINTER(r);
}

/* laplace_angular4d_ops: the same keys over each point's direction, ordered by <=>. A leaf's angle is <=>'s, bit for
 * bit: the same direction, chord and arcsine. An inner box gives a chord no longer than to any direction in it, and
 * the angle is monotone in the chord. The executor rechecks leaf values. */
PG_FUNCTION_INFO_V1(laplace_angular4d_gist_compress);
Datum laplace_angular4d_gist_compress(PG_FUNCTION_ARGS){
    GISTENTRY *e = (GISTENTRY *)PG_GETARG_POINTER(0);
    if (!e->leafkey) PG_RETURN_POINTER(e);
    GISTENTRY *r = palloc(sizeof *r); Box4 *b = palloc(sizeof *b); double u[4];
    direction_of(point_of(e->key), u); box_of_point(b, u);
    gistentryinit(*r, PointerGetDatum(b), e->rel, e->page, e->offset, false);
    PG_RETURN_POINTER(r);
}

PG_FUNCTION_INFO_V1(laplace_angular4d_gist_distance);
Datum laplace_angular4d_gist_distance(PG_FUNCTION_ARGS){
    GISTENTRY *e = (GISTENTRY *)PG_GETARG_POINTER(0);
    StrategyNumber strategy = (StrategyNumber)PG_GETARG_UINT16(2); bool *recheck = (bool *)PG_GETARG_POINTER(4);
    if (strategy != LAPLACE_KNN) ereport(ERROR, (errmsg("laplace_angular4d_ops: unknown strategy %u", strategy)));
    double u[4]; direction_of(point_of(PG_GETARG_DATUM(1)), u);
    *recheck = true;
    PG_RETURN_FLOAT8(angle_of_chord(box4_distance((const Box4 *)DatumGetPointer(e->key), u)));
}

PG_FUNCTION_INFO_V1(laplace_point4d_gist_consistent);
Datum laplace_point4d_gist_consistent(PG_FUNCTION_ARGS){
    /* The class has an ordering operator only; GiST calls this for search operators, of which there are none. */
    bool *recheck = (bool *)PG_GETARG_POINTER(4);
    *recheck = true;
    PG_RETURN_BOOL(true);
}

/* An inner key: the box, and for a path key (below) its ends marked absent. Every key starts with its Box4, so the
 * box functions serve both key sizes. */
static void *inner_key(const Box4 *b, size_t size){
    float *k = palloc(size); memcpy(k, b, sizeof *b);
    for (size_t i = sizeof *b / sizeof(float); i < size / sizeof(float); i++) k[i] = NAN;
    return k;
}
static Datum keys_union(GistEntryVector *v, int *size, size_t keysize){
    Box4 u = *(const Box4 *)DatumGetPointer(v->vector[0].key);
    for (int i = 1; i < v->n; i++) box_join(&u, (const Box4 *)DatumGetPointer(v->vector[i].key));
    *size = (int)keysize;
    return PointerGetDatum(inner_key(&u, keysize));
}
PG_FUNCTION_INFO_V1(laplace_point4d_gist_union);
Datum laplace_point4d_gist_union(PG_FUNCTION_ARGS){
    return keys_union((GistEntryVector *)PG_GETARG_POINTER(0), (int *)PG_GETARG_POINTER(1), sizeof(Box4));
}

/* Growth of the edge sum, so a point (all edges 0) still costs what it stretches. */
PG_FUNCTION_INFO_V1(laplace_point4d_gist_penalty);
Datum laplace_point4d_gist_penalty(PG_FUNCTION_ARGS){
    const Box4 *o = (const Box4 *)DatumGetPointer(((GISTENTRY *)PG_GETARG_POINTER(0))->key);
    const Box4 *n = (const Box4 *)DatumGetPointer(((GISTENTRY *)PG_GETARG_POINTER(1))->key);
    float *penalty = (float *)PG_GETARG_POINTER(2);
    Box4 j = *o; box_join(&j, n);
    *penalty = (float)(box_edges(&j) - box_edges(o));
    PG_RETURN_POINTER(penalty);
}

/* Split on the axis where the entries' centres spread most, at the median: two halves of equal size, ordered by
 * centre then by position, so the split is the same on every machine. */
typedef struct { double c; OffsetNumber i; } Centre;
static int centre_cmp(const void *a, const void *b){
    const Centre *x = a, *y = b;
    bool xn = isnan(x->c), yn = isnan(y->c);
    if (xn != yn) return xn ? 1 : -1;
    if (!xn) {
        if (x->c < y->c) return -1;
        if (x->c > y->c) return 1;
    }
    return (int)x->i - (int)y->i;
}
static Datum keys_split(GistEntryVector *v, GIST_SPLITVEC *s, size_t keysize){
    OffsetNumber last = (OffsetNumber)(v->n - 1);
    int n = last - FirstOffsetNumber + 1, axis = 0; double best = -1;
    for (int d = 0; d < 4; d++) {
        double lo = INFINITY, hi = -INFINITY;
        for (OffsetNumber i = FirstOffsetNumber; i <= last; i++) {
            const Box4 *b = (const Box4 *)DatumGetPointer(v->vector[i].key); double c = (b->lo[d] + b->hi[d]) / 2.0;
            lo = c < lo ? c : lo; hi = c > hi ? c : hi;
        }
        if (hi - lo > best) { best = hi - lo; axis = d; }
    }
    Centre *c = palloc(sizeof *c * (size_t)n);
    for (OffsetNumber i = FirstOffsetNumber; i <= last; i++) {
        const Box4 *b = (const Box4 *)DatumGetPointer(v->vector[i].key);
        c[i - FirstOffsetNumber] = (Centre){ (b->lo[axis] + b->hi[axis]) / 2.0, i };
    }
    lp_sort(c, (size_t)n, sizeof *c, centre_cmp);
    s->spl_left = palloc(sizeof(OffsetNumber) * (size_t)n); s->spl_right = palloc(sizeof(OffsetNumber) * (size_t)n);
    s->spl_nleft = s->spl_nright = 0;
    Box4 lb, rb, *l = &lb, *r = &rb;
    for (int k = 0; k < n; k++) {
        const Box4 *b = (const Box4 *)DatumGetPointer(v->vector[c[k].i].key);
        if (k < n / 2) { if (s->spl_nleft++ == 0) *l = *b; else box_join(l, b); s->spl_left[s->spl_nleft - 1] = c[k].i; }
        else { if (s->spl_nright++ == 0) *r = *b; else box_join(r, b); s->spl_right[s->spl_nright - 1] = c[k].i; }
    }
    s->spl_ldatum = PointerGetDatum(inner_key(l, keysize)); s->spl_rdatum = PointerGetDatum(inner_key(r, keysize));
    return PointerGetDatum(s);
}
PG_FUNCTION_INFO_V1(laplace_point4d_gist_picksplit);
Datum laplace_point4d_gist_picksplit(PG_FUNCTION_ARGS){
    return keys_split((GistEntryVector *)PG_GETARG_POINTER(0), (GIST_SPLITVEC *)PG_GETARG_POINTER(1), sizeof(Box4));
}


PG_FUNCTION_INFO_V1(laplace_point4d_gist_same);
Datum laplace_point4d_gist_same(PG_FUNCTION_ARGS){
    const Box4 *a = (const Box4 *)PG_GETARG_POINTER(0), *b = (const Box4 *)PG_GETARG_POINTER(1); bool *r = (bool *)PG_GETARG_POINTER(2);
    *r = memcmp(a, b, sizeof *a) == 0;
    PG_RETURN_POINTER(r);
}

/* Admissible lower bound on exact angular distance (<=>) from query q to any non-zero point in outward-rounded Box4.
 * Serves ORDER BY coord <=> q and laplace_knn4d(angular => true) directly over entity_coord (laplace_point4d_ops)
 * without requiring a duplicate entity_angular GiST index. */
static double box4_ray_deriv(const Box4 *b, const double u[4], double t){
    double acc[4];
    for (int d = 0; d < 4; d++) {
        double x = t * u[d], lo = (double)b->lo[d], hi = (double)b->hi[d];
        double cl = x < lo ? lo : x > hi ? hi : x;
        acc[d] = u[d] * (x - cl);
    }
    return ((acc[0] + acc[1]) + acc[2]) + acc[3];
}
static double box4_angular_distance(const Box4 *b, const double q[4]){
    if (box_is_nan(b)) return NAN;
    double u[4];
    direction_of(q, u);
    if (isnan(u[0])) return 0.0;
    bool has_origin = true;
    double m2[4], max_d[4];
    for (int d = 0; d < 4; d++) {
        double lo = (double)b->lo[d], hi = (double)b->hi[d];
        if (lo > 0.0 || hi < 0.0) has_origin = false;
        double m = fmax(fabs(lo), fabs(hi));
        m2[d] = m * m;
        max_d[d] = fmax(u[d] * lo, u[d] * hi);
    }
    if (has_origin) return 0.0;
    double rmax = sqrt(((m2[0] + m2[1]) + m2[2]) + m2[3]) * (1.0 + 1e-12);
    if (!(rmax > 0.0)) return 0.0;
    double unorm = sqrt(((u[0] * u[0] + u[1] * u[1]) + u[2] * u[2]) + u[3] * u[3]);
    if (!(unorm > 0.0)) return 0.0;
    double max_dot = ((max_d[0] + max_d[1]) + max_d[2]) + max_d[3];
    double raw_ang;
    if (max_dot <= 0.0) {
        double c = max_dot / (unorm * rmax);
        if (c < -1.0) c = -1.0;
        if (c > 0.0) c = 0.0;
        raw_ang = acos(c);
    } else {
        double t_lo = 0.0, t_hi = (2.0 * rmax) / unorm;
        double d0 = box4_ray_deriv(b, u, 0.0);
        if (d0 >= 0.0) {
            t_hi = 0.0;
        } else {
            /* box4_ray_deriv is piecewise-linear and non-decreasing with at most
             * 8 positive breakpoints (lo[d]/u[d], hi[d]/u[d]). Solve the exact
             * linear root in O(1) and self-certify the [t_lo, t_hi] bracket; fall
             * back to 52-step bisection only on degenerate numerical cancellation. */
            double bp[8];
            int nb = 0;
            for (int d = 0; d < 4; d++) {
                if (fabs(u[d]) > 1e-18) {
                    double t1 = (double)b->lo[d] / u[d];
                    double t2 = (double)b->hi[d] / u[d];
                    if (t1 > 0.0 && isfinite(t1)) bp[nb++] = t1;
                    if (t2 > 0.0 && isfinite(t2)) bp[nb++] = t2;
                }
            }
            for (int a = 1; a < nb; a++) {
                double v = bp[a];
                int j = a - 1;
                while (j >= 0 && bp[j] > v) { bp[j + 1] = bp[j]; j--; }
                bp[j + 1] = v;
            }
            double t_prev = 0.0, d_prev = d0, t_star = 0.0;
            bool solved = false;
            for (int j = 0; j < nb; j++) {
                if (bp[j] <= t_prev) continue;
                double d_cur = box4_ray_deriv(b, u, bp[j]);
                if (d_cur >= 0.0) {
                    double denom = d_cur - d_prev;
                    t_star = (denom > 0.0) ? (t_prev + (bp[j] - t_prev) * (-d_prev / denom)) : bp[j];
                    solved = true;
                    break;
                }
                t_prev = bp[j];
                d_prev = d_cur;
            }
            if (!solved) {
                double u2 = unorm * unorm;
                t_star = (u2 > 0.0) ? (t_prev - d_prev / u2) : t_hi;
            }
            bool certified = false;
            if (isfinite(t_star) && t_star >= 0.0) {
                double cand_lo = t_star * (1.0 - 1e-11) - 1e-14;
                if (cand_lo < 0.0) cand_lo = 0.0;
                double cand_hi = t_star * (1.0 + 1e-11) + 1e-14;
                if (box4_ray_deriv(b, u, cand_lo) <= 0.0 && box4_ray_deriv(b, u, cand_hi) >= 0.0) {
                    t_lo = cand_lo;
                    t_hi = cand_hi;
                    certified = true;
                }
            }
            if (!certified) {
                for (int it = 0; it < 52; it++) {
                    double mid = 0.5 * (t_lo + t_hi);
                    if (box4_ray_deriv(b, u, mid) <= 0.0) t_lo = mid;
                    else t_hi = mid;
                }
            }
        }
        double g2[4];
        for (int d = 0; d < 4; d++) {
            double a = fmin(t_lo * u[d], t_hi * u[d]);
            double c = fmax(t_lo * u[d], t_hi * u[d]);
            double lo = (double)b->lo[d], hi = (double)b->hi[d];
            double g = c < lo ? lo - c : a > hi ? a - hi : 0.0;
            g2[d] = g * g;
        }
        double dmin = sqrt(((g2[0] + g2[1]) + g2[2]) + g2[3]);
        double s = dmin / rmax;
        if (s > 1.0) s = 1.0;
        raw_ang = asin(s);
    }
    return raw_ang > 1e-12 ? raw_ang - 1e-12 : 0.0;
}

/* The query is read in place each call: a POINT ZM is stored inline, so this is a header check, not a copy. */
PG_FUNCTION_INFO_V1(laplace_point4d_gist_distance);
Datum laplace_point4d_gist_distance(PG_FUNCTION_ARGS){
    GISTENTRY *e = (GISTENTRY *)PG_GETARG_POINTER(0);
    StrategyNumber strategy = (StrategyNumber)PG_GETARG_UINT16(2); bool *recheck = (bool *)PG_GETARG_POINTER(4);
    const Box4 *box = (const Box4 *)DatumGetPointer(e->key);
    const double *q = point_of(PG_GETARG_DATUM(1));
    *recheck = true;    /* always evaluate the exact ordering operator on heap leaves */
    if (strategy == LAPLACE_KNN)
        PG_RETURN_FLOAT8(box4_distance(box, q));
    if (strategy == LAPLACE_KNN_ANGULAR)
        PG_RETURN_FLOAT8(box4_angular_distance(box, q));
    ereport(ERROR, (errmsg("laplace_point4d_ops: unknown strategy %u", strategy)));
    PG_RETURN_FLOAT8(0.0);
}

/* ---------------------------------------------------------------- laplace_path4d_ops: Fréchet KNN
 * Keys over LINESTRING ZM (a POINT ZM is a path of one vertex): the vertices' box, and at a leaf the first and last
 * vertex (inner keys mark them absent), 64 bytes. Ordered by <%>, laplace_frechet4d, the discrete Fréchet distance
 * (lp_frechet4). Every coupling pairs the first vertices, pairs the last ones, and pairs each query vertex with some
 * vertex of the path, which lies in the box. So the Fréchet distance is at least the largest of: the query vertices'
 * distances to the box, and at a leaf the first-to-first and last-to-last distances. Each is summed in lp_frechet4's
 * order, and the gap to a box is no larger than the difference to any point in it, so the bound never exceeds the
 * exact distance; the leaf is rechecked, which puts the rows in exact Fréchet order. The class also orders by <%%>,
 * the discrete Hausdorff distance (lp_hausdorff4): it too pairs each query vertex with some vertex of the path, so the
 * box term bounds it (the ends do not pair up under it). */
typedef struct { Box4 box; float first[4], last[4]; } PathKey;
StaticAssertDecl(sizeof(PathKey) == 64, "laplace_path4d_key storage length");

static inline double d2_of_f32(const double *q, const float *p){
    double g[4];
    for (int d = 0; d < 4; d++) {
        double d0 = fabs(q[d] - (double)p[d]);
        float up = nextafterf(p[d], INFINITY);
        double eps = fabs((double)up - (double)p[d]);
        g[d] = d0 > eps ? d0 - eps : 0.0;
    }
    return ((g[0] * g[0] + g[1] * g[1]) + g[2] * g[2]) + g[3] * g[3];
}
static inline double box_gap2(const Box4 *b, const double q[4]){
    double g[4];
    for (int d = 0; d < 4; d++) {
        double lo = (double)b->lo[d], hi = (double)b->hi[d];
        g[d] = q[d] < lo ? lo - q[d] : q[d] > hi ? q[d] - hi : 0.0;
    }
    return ((g[0] * g[0] + g[1] * g[1]) + g[2] * g[2]) + g[3] * g[3];
}
static Geo require_path(Geo g){
    if (g.p.n == 0) ereport(ERROR, (errmsg("laplace_path4d_ops: expected a LINESTRING ZM or POINT ZM with a vertex")));
    return g;
}

/* The key type exists for the index's storage only: shown as its box, never typed in. */
PG_FUNCTION_INFO_V1(laplace_path4d_key_in);
Datum laplace_path4d_key_in(PG_FUNCTION_ARGS){
    ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED), errmsg("laplace_path4d_key is an index key, not an input type")));
    PG_RETURN_NULL();
}
PG_FUNCTION_INFO_V1(laplace_path4d_key_out);
Datum laplace_path4d_key_out(PG_FUNCTION_ARGS){ return DirectFunctionCall1(laplace_box4d_out, PG_GETARG_DATUM(0)); }

PG_FUNCTION_INFO_V1(laplace_path4d_gist_compress);
Datum laplace_path4d_gist_compress(PG_FUNCTION_ARGS){
    GISTENTRY *e = (GISTENTRY *)PG_GETARG_POINTER(0);
    if (!e->leafkey) PG_RETURN_POINTER(e);
    ScopedGeo g = require_path(geo_of(e->key)); const double *x = xyzm(&g); size_t n = g.p.n;
    GISTENTRY *r = palloc(sizeof *r); PathKey *k = palloc(sizeof *k);
    box_of_point(&k->box, x);
    for (size_t i = 1; i < n; i++) { Box4 v; box_of_point(&v, x + 4 * i); box_join(&k->box, &v); }
    for (int d = 0; d < 4; d++) { k->first[d] = (float)x[d]; k->last[d] = (float)x[4 * (n - 1) + d]; }
    gistentryinit(*r, PointerGetDatum(k), e->rel, e->page, e->offset, false);
    PG_RETURN_POINTER(r);
}

PG_FUNCTION_INFO_V1(laplace_path4d_gist_union);
Datum laplace_path4d_gist_union(PG_FUNCTION_ARGS){
    return keys_union((GistEntryVector *)PG_GETARG_POINTER(0), (int *)PG_GETARG_POINTER(1), sizeof(PathKey));
}
PG_FUNCTION_INFO_V1(laplace_path4d_gist_picksplit);
Datum laplace_path4d_gist_picksplit(PG_FUNCTION_ARGS){
    return keys_split((GistEntryVector *)PG_GETARG_POINTER(0), (GIST_SPLITVEC *)PG_GETARG_POINTER(1), sizeof(PathKey));
}
PG_FUNCTION_INFO_V1(laplace_path4d_gist_same);
Datum laplace_path4d_gist_same(PG_FUNCTION_ARGS){
    bool *r = (bool *)PG_GETARG_POINTER(2);
    *r = memcmp(PG_GETARG_POINTER(0), PG_GETARG_POINTER(1), sizeof(PathKey)) == 0;
    PG_RETURN_POINTER(r);
}

PG_FUNCTION_INFO_V1(laplace_path4d_gist_distance);
Datum laplace_path4d_gist_distance(PG_FUNCTION_ARGS){
    GISTENTRY *e = (GISTENTRY *)PG_GETARG_POINTER(0);
    StrategyNumber strategy = (StrategyNumber)PG_GETARG_UINT16(2); bool *recheck = (bool *)PG_GETARG_POINTER(4);
    if (strategy != LAPLACE_KNN && strategy != LAPLACE_KNN_HAUSDORFF) ereport(ERROR, (errmsg("laplace_path4d_ops: unknown strategy %u", strategy)));
    const PathKey *k = (const PathKey *)DatumGetPointer(e->key);
    ScopedGeo q = require_path(geo_of(PG_GETARG_DATUM(1))); const double *x = xyzm(&q); size_t n = q.p.n;
    double b2 = 0;
    for (size_t i = 0; i < n; i++) { double g = box_gap2(&k->box, x + 4 * i); if (g > b2) b2 = g; }
    if (strategy == LAPLACE_KNN && GIST_LEAF(e)) {   /* the ends pair up under Fréchet only */
        double f = d2_of_f32(x, k->first), l = d2_of_f32(x + 4 * (n - 1), k->last);
        if (f > b2) b2 = f;
        if (l > b2) b2 = l;
    }
    *recheck = true;   /* a lower bound: the executor computes <%> on the row and reorders */
    PG_RETURN_FLOAT8(sqrt(b2));
}

PG_FUNCTION_INFO_V1(laplace_hausdorff4d);
Datum laplace_hausdorff4d(PG_FUNCTION_ARGS){
    ScopedGeo a = require_path(geo_of(PG_GETARG_DATUM(0))), b = require_path(geo_of(PG_GETARG_DATUM(1)));
    PG_RETURN_FLOAT8(lp_hausdorff4(xyzm(&a), a.p.n, xyzm(&b), b.p.n));
}

PG_FUNCTION_INFO_V1(laplace_subtrajectory_frechet4d);
Datum laplace_subtrajectory_frechet4d(PG_FUNCTION_ARGS){
    TupleDesc desc;
    if (get_call_result_type(fcinfo, NULL, &desc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR, (errmsg("laplace_subtrajectory_frechet4d requires composite result")));
    ScopedGeo a = require_path(geo_of(PG_GETARG_DATUM(0))), b = require_path(geo_of(PG_GETARG_DATUM(1)));
    size_t ms = 0, me = 0;
    double dist = lp_frechet4_sub(xyzm(&a), a.p.n, xyzm(&b), b.p.n, &ms, &me);
    Datum vals[3] = { Float8GetDatum(dist), Int32GetDatum((int32)ms + 1), Int32GetDatum((int32)me + 1) };
    bool nulls[3] = { false, false, false };
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(BlessTupleDesc(desc), vals, nulls)));
}

/* ---------------------------------------------------------------- 4D boxes as Hilbert ranges
 * The cells of the box between two corners, as ranges of the stored Hilbert values: a table's hilbert column holds
 * lp_hilbert4 XOR 2^63 (bigint order = Hilbert order), so each range maps to one btree range. The cells come from
 * the corners as lp_hilbert4 makes them (lp_hilbert4_axis), so the ranges cover every point in the box; a cell on the
 * box's faces also holds points outside it, which laplace_within4d filters. Flat: lo, hi, lo, hi, ... */
PG_FUNCTION_INFO_V1(laplace_hilbert_ranges_flat);
Datum laplace_hilbert_ranges_flat(PG_FUNCTION_ARGS){
    const double *a = point_of(PG_GETARG_DATUM(0)), *b = point_of(PG_GETARG_DATUM(1)); int32 cap = PG_GETARG_INT32(2);
    if (cap < 1 || cap > 65536) ereport(ERROR, (errmsg("laplace_hilbert_ranges: the budget is 1 to 65536 ranges, not %d", cap)));
    uint32_t lo[4], hi[4];
    for (int d = 0; d < 4; d++) { lo[d] = lp_hilbert4_axis(a[d]); hi[d] = lp_hilbert4_axis(b[d]); }
    lp_hrange *r = palloc(sizeof *r * (size_t)cap);
    size_t n = lp_hilbert4_ranges(lo, hi, r, (size_t)cap);
    Datum *v = palloc(sizeof *v * (2 * n + 1));
    for (size_t i = 0; i < n; i++) {
        v[2 * i] = Int64GetDatum((int64)(r[i].lo ^ 0x8000000000000000ull));
        v[2 * i + 1] = Int64GetDatum((int64)(r[i].hi ^ 0x8000000000000000ull));
    }
    PG_RETURN_ARRAYTYPE_P(construct_array_builtin(v, (int)(2 * n), INT8OID));
}

/* A point inside the box between two corners, faces included. */
PG_FUNCTION_INFO_V1(laplace_within4d);
Datum laplace_within4d(PG_FUNCTION_ARGS){
    const double *p = point_of(PG_GETARG_DATUM(0)), *a = point_of(PG_GETARG_DATUM(1)), *b = point_of(PG_GETARG_DATUM(2));
    for (int d = 0; d < 4; d++) if (!(p[d] >= a[d] && p[d] <= b[d])) PG_RETURN_BOOL(false);
    PG_RETURN_BOOL(true);
}

/* ---------------------------------------------------------------- sorted build */
/* The sort compares each key's Hilbert index, computed once per key as its abbreviation (a Datum is 64 bits), so the
 * full comparison is only the fallback the sort may ask for. */
static int hilbert_cmp(Datum a, Datum b, SortSupport ssup){
    uint64 x = box_hilbert((const Box4 *)DatumGetPointer(a)), y = box_hilbert((const Box4 *)DatumGetPointer(b));
    (void)ssup;
    return x < y ? -1 : x > y;
}
static Datum hilbert_abbrev(Datum key, SortSupport ssup){ (void)ssup; return UInt64GetDatum(box_hilbert((const Box4 *)DatumGetPointer(key))); }
static bool hilbert_abbrev_abort(int memtupcount, SortSupport ssup){ (void)memtupcount; (void)ssup; return false; }
PG_FUNCTION_INFO_V1(laplace_point4d_gist_sortsupport);
Datum laplace_point4d_gist_sortsupport(PG_FUNCTION_ARGS){
    SortSupport ssup = (SortSupport)PG_GETARG_POINTER(0);
    if (ssup->abbreviate) {
        ssup->comparator = ssup_datum_unsigned_cmp;
        ssup->abbrev_converter = hilbert_abbrev;
        ssup->abbrev_abort = hilbert_abbrev_abort;
        ssup->abbrev_full_comparator = hilbert_cmp;
    } else
        ssup->comparator = hilbert_cmp;
    PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(laplace_hilbert_ranges);
Datum laplace_hilbert_ranges(PG_FUNCTION_ARGS){
    TupleDesc descriptor;
    Tuplestorestate *output = set_begin(fcinfo, "laplace_hilbert_ranges", &descriptor);
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1)) PG_RETURN_NULL();
    int32 cap = PG_ARGISNULL(2) ? 64 : PG_GETARG_INT32(2);
    if (cap < 1 || cap > 65536)
        ereport(ERROR, (errmsg("laplace_hilbert_ranges: the budget is 1 to 65536 ranges, not %d", cap)));
    const double *a = point_of(PG_GETARG_DATUM(0)), *b = point_of(PG_GETARG_DATUM(1));
    uint32_t lo[4], hi[4];
    for (int d = 0; d < 4; d++) { lo[d] = lp_hilbert4_axis(a[d]); hi[d] = lp_hilbert4_axis(b[d]); }
    lp_hrange *r = palloc(sizeof *r * (size_t)cap);
    size_t n = lp_hilbert4_ranges(lo, hi, r, (size_t)cap);
    for (size_t i = 0; i < n; i++) {
        Datum v[2] = {
            Int64GetDatum((int64)(r[i].lo ^ 0x8000000000000000ull)),
            Int64GetDatum((int64)(r[i].hi ^ 0x8000000000000000ull))
        };
        bool nl[2] = {false, false};
        set_put(fcinfo, output, descriptor, v, nl);
    }
    pfree(r);
    return (Datum)0;
}

PG_FUNCTION_INFO_V1(laplace_hilbert_ball_ranges_flat);
Datum laplace_hilbert_ball_ranges_flat(PG_FUNCTION_ARGS){
    const double *pt = point_of(PG_GETARG_DATUM(0));
    double radius = PG_GETARG_FLOAT8(1);
    int32 cap = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 64;
    if (cap < 1 || cap > 65536)
        ereport(ERROR, (errmsg("laplace_hilbert_ball_ranges: the budget is 1 to 65536 ranges, not %d", cap)));
    if (isnan(radius) || radius < 0.0)
        ereport(ERROR, (errmsg("laplace_hilbert_ball_ranges: radius must be non-negative")));
    lp_coord c;
    lp_coord_trunc(pt, &c);
    lp_hrange *r = palloc(sizeof *r * (size_t)cap);
    size_t n = lp_hilbert4_ball_ranges(&c, radius, r, (size_t)cap);
    Datum *v = palloc(sizeof *v * (2 * n + 1));
    for (size_t i = 0; i < n; i++) {
        v[2 * i] = Int64GetDatum((int64)(r[i].lo ^ 0x8000000000000000ull));
        v[2 * i + 1] = Int64GetDatum((int64)(r[i].hi ^ 0x8000000000000000ull));
    }
    ArrayType *arr = construct_array_builtin(v, (int)(2 * n), INT8OID);
    pfree(v);
    pfree(r);
    PG_RETURN_ARRAYTYPE_P(arr);
}

PG_FUNCTION_INFO_V1(laplace_hilbert_ball_ranges);
Datum laplace_hilbert_ball_ranges(PG_FUNCTION_ARGS){
    TupleDesc descriptor;
    Tuplestorestate *output = set_begin(fcinfo, "laplace_hilbert_ball_ranges", &descriptor);
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1)) PG_RETURN_NULL();
    const double *pt = point_of(PG_GETARG_DATUM(0));
    double radius = PG_GETARG_FLOAT8(1);
    int32 cap = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 64;
    if (cap < 1 || cap > 65536)
        ereport(ERROR, (errmsg("laplace_hilbert_ball_ranges: the budget is 1 to 65536 ranges, not %d", cap)));
    if (isnan(radius) || radius < 0.0)
        ereport(ERROR, (errmsg("laplace_hilbert_ball_ranges: radius must be non-negative")));
    lp_coord c;
    lp_coord_trunc(pt, &c);
    lp_hrange *r = palloc(sizeof *r * (size_t)cap);
    size_t n = lp_hilbert4_ball_ranges(&c, radius, r, (size_t)cap);
    for (size_t i = 0; i < n; i++) {
        Datum v[2] = {
            Int64GetDatum((int64)(r[i].lo ^ 0x8000000000000000ull)),
            Int64GetDatum((int64)(r[i].hi ^ 0x8000000000000000ull))
        };
        bool nl[2] = {false, false};
        set_put(fcinfo, output, descriptor, v, nl);
    }
    pfree(r);
    return (Datum)0;
}

