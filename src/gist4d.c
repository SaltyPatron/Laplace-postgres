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
#include "postgres.h"
#include "pg_core.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "access/genam.h"
#include "access/gist.h"
#include "access/itup.h"
#include "access/relscan.h"
#include "access/skey.h"
#include "access/stratnum.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/visibilitymap.h"
#include "utils/sortsupport.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/partcache.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "partitioning/partdesc.h"
#include "partitioning/partbounds.h"
#include "storage/bufmgr.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_index.h"
#include "catalog/partition.h"
#include "catalog/pg_type.h"
#include "geo.h"
#include "laplace/laplace.h"
#include <math.h>

typedef struct { float lo[4], hi[4]; } Box4;
StaticAssertDecl(sizeof(Box4) == 32, "laplace_box4d storage length");

static inline float f32_lo(double v){
    if (isnan(v)) return NAN;
    float f = (float)v;
    return (double)f > v ? nextafterf(f, -INFINITY) : f;
}
static inline float f32_hi(double v){
    if (isnan(v)) return NAN;
    float f = (float)v;
    return (double)f < v ? nextafterf(f, INFINITY) : f;
}

#define LAPLACE_KNN 15             /* ORDER BY geometry <~>, <=> or <%> geometry: each class's own distance */
#define LAPLACE_KNN_HAUSDORFF 16   /* ORDER BY geometry <%%> geometry (laplace_path4d_ops) */
#define LAPLACE_KNN_ANGULAR 17     /* ORDER BY geometry <=> geometry on laplace_point4d_ops (entity_coord) */

/* ---------------------------------------------------------------- the key type */
static const double *point_of(Datum d){
    Geo g = geo_of(d);
    if (g.type != 1 || g.p.n != 1) ereport(ERROR, (errmsg("laplace_point4d_ops: expected a POINT ZM, not an empty point or a LINESTRING")));
    return xyzm(&g);
}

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
static inline void direction_of(const double p[4], double u[4]){
    double n = sqrt(((p[0] * p[0] + p[1] * p[1]) + p[2] * p[2]) + p[3] * p[3]);
    for (int d = 0; d < 4; d++) u[d] = p[d] / n;
}
/* The angle from a chord between unit vectors: 2 asin(c/2), with c/2 held to 1 (unit vectors are unit within
 * rounding, so a chord between opposite ones can exceed 2 by an ulp). Monotone in c. */
static inline double angle_of_chord(double c){ double h = c / 2.0; return 2.0 * asin(h > 1.0 ? 1.0 : h); }   /* NaN (the origin) passes through */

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
        if (box4_ray_deriv(b, u, 0.0) >= 0.0) {
            t_hi = 0.0;
        } else {
            for (int it = 0; it < 52; it++) {
                double mid = 0.5 * (t_lo + t_hi);
                if (box4_ray_deriv(b, u, mid) <= 0.0) t_lo = mid;
                else t_hi = mid;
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
static Geo path_of(Datum d){
    Geo g = geo_of(d);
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
    Geo g = path_of(e->key); const double *x = xyzm(&g); size_t n = g.p.n;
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
    Geo q = path_of(PG_GETARG_DATUM(1)); const double *x = xyzm(&q); size_t n = q.p.n;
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
    Geo a = path_of(PG_GETARG_DATUM(0)), b = path_of(PG_GETARG_DATUM(1));
    PG_RETURN_FLOAT8(lp_hausdorff4(xyzm(&a), a.p.n, xyzm(&b), b.p.n));
}

PG_FUNCTION_INFO_V1(laplace_subtrajectory_frechet4d);
Datum laplace_subtrajectory_frechet4d(PG_FUNCTION_ARGS){
    TupleDesc desc;
    if (get_call_result_type(fcinfo, NULL, &desc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR, (errmsg("laplace_subtrajectory_frechet4d requires composite result")));
    Geo a = path_of(PG_GETARG_DATUM(0)), b = path_of(PG_GETARG_DATUM(1));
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

typedef struct {
    Relation part;
    Relation idx;
    IndexScanDesc scan;
    TupleTableSlot *slot;
    AttrNumber a_tier;
    AttrNumber a_mask;
    Oid mask_type;
    Oid ent_type;
    RegProcedure eq_proc;
    Oid eq_coll;
} TierPartProbe;

static void tier_probes_close(TierPartProbe *probes, int nprobes){
    if (!probes) return;
    for (int i = 0; i < nprobes; i++) {
        if (probes[i].scan) index_endscan(probes[i].scan);
        if (probes[i].slot) ExecDropSingleTupleTableSlot(probes[i].slot);
        if (probes[i].idx) index_close(probes[i].idx, NoLock);
        if (probes[i].part) table_close(probes[i].part, NoLock);
    }
    pfree(probes);
}

static bool tier_probes_open(int16 min_tier, bool has_max_tier, int16 max_tier, Snapshot snap,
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

static bool tier_probes_match(TierPartProbe *probes, int nprobes, const lp_id *cid,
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

/* ---------------------------------------------------------------- Direct-AM Hilbert B-tree kernels */
typedef struct {
    lp_id id;
    int64 hilbert;
} HilbertNeighbor;

static Oid find_btree_on(Relation part, AttrNumber col0, int min_keys, AttrNumber col1)
{
    List *idxs = RelationGetIndexList(part);
    ListCell *lc;
    Oid found = InvalidOid;
    foreach(lc, idxs) {
        Oid ioid = lfirst_oid(lc);
        Relation idx = index_open(ioid, AccessShareLock);
        if (idx->rd_rel->relam == BTREE_AM_OID && idx->rd_index &&
            idx->rd_index->indisvalid && idx->rd_index->indisready && idx->rd_index->indislive &&
            RelationGetIndexPredicate(idx) == NIL &&
            idx->rd_index->indnkeyatts >= min_keys &&
            idx->rd_index->indkey.values[0] == col0 &&
            (min_keys < 2 || idx->rd_index->indkey.values[1] == col1)) {
            found = ioid;
            index_close(idx, NoLock);
            break;
        }
        index_close(idx, NoLock);
    }
    list_free(idxs);
    return found;
}

static int cmp_hilb_asc(const void *pa, const void *pb)
{
    const HilbertNeighbor *a = pa, *b = pb;
    if (a->hilbert != b->hilbert) return a->hilbert < b->hilbert ? -1 : 1;
    return memcmp(a->id.b, b->id.b, sizeof(lp_id));
}

static int cmp_hilb_desc(const void *pa, const void *pb)
{
    const HilbertNeighbor *a = pa, *b = pb;
    if (a->hilbert != b->hilbert) return a->hilbert > b->hilbert ? -1 : 1;
    return -memcmp(a->id.b, b->id.b, sizeof(lp_id));
}

static void insert_hilb_topk(HilbertNeighbor *buf, int *cnt, int cap, const HilbertNeighbor *item, bool desc)
{
    if (cap <= 0) return;
    if (*cnt < cap) {
        int i = (*cnt)++;
        while (i > 0 && (desc ? cmp_hilb_desc(item, &buf[i - 1]) : cmp_hilb_asc(item, &buf[i - 1])) < 0) {
            buf[i] = buf[i - 1];
            i--;
        }
        buf[i] = *item;
    } else if ((desc ? cmp_hilb_desc(item, &buf[cap - 1]) : cmp_hilb_asc(item, &buf[cap - 1])) < 0) {
        int i = cap - 1;
        while (i > 0 && (desc ? cmp_hilb_desc(item, &buf[i - 1]) : cmp_hilb_asc(item, &buf[i - 1])) < 0) {
            buf[i] = buf[i - 1];
            i--;
        }
        buf[i] = *item;
    }
}

/* Index membership must cover the entire codespace even if the inserting
 * backend has selected a subset of ROM shards. Keep only the missing IDs
 * in that case. A reader still applies its own active profile below. */
PG_FUNCTION_INFO_V1(laplace_is_atom_id);
Datum laplace_is_atom_id(PG_FUNCTION_ARGS)
{
    static const lp_tier0_record *atoms;
    static lp_idmap *unmapped;
    if (!atoms) {
        const lp_tier0_record *rom = lp_pg_tier0();
        uint32 branches = lp_tier0_active_branches(rom);
        if (branches != LP_TIER0_BRANCH_ALL) {
            lp_idmap *other = lp_idmap_new();
            PG_TRY(); {
                for (uint32 cp = 0; cp < LP_TIER0_COUNT; cp++) {
                    CHECK_FOR_INTERRUPTS();
                    if (branches & (1u << lp_tier0_shard_of(cp))) continue;
                    lp_id id;
                    lp_id_codepoint(cp, &id);
                    lp_idmap_put(other, &id, NULL);
                }
            } PG_CATCH(); {
                lp_idmap_free(other);
                PG_RE_THROW();
            } PG_END_TRY();
            unmapped = other;
        }
        atoms = rom;
    }
    const lp_id *id = (const lp_id *)PG_GETARG_POINTER(0);
    PG_RETURN_BOOL(lp_tier0_contains(atoms, id) || (unmapped && lp_idmap_find(unmapped, id) >= 0));
}

static Relation hilbert_index(Relation part, Oid parent_index, AttrNumber key, AttrNumber id)
{
    Oid oid = index_get_partition(part, parent_index);
    if (!OidIsValid(oid))
        ereport(ERROR, (errmsg("laplace_hilbert_neighbors: missing partition index on %s", RelationGetRelationName(part))));
    Relation idx = index_open(oid, AccessShareLock);
    if (idx->rd_rel->relam != BTREE_AM_OID || !idx->rd_index->indisvalid ||
        idx->rd_index->indnkeyatts != 2 || idx->rd_index->indkey.values[0] != key ||
        idx->rd_index->indkey.values[1] != id)
        ereport(ERROR, (errmsg("laplace_hilbert_neighbors: invalid Hilbert index on %s", RelationGetRelationName(part))));
    return idx;
}

/* Both seeks and the boundary-tie pass use the same ordered candidate set. */
PG_FUNCTION_INFO_V1(laplace_hilbert_neighbors);
static bool hilb_cand_matches_tier(const lp_id *id, int16 target_tier,
                                   TierPartProbe *tprobes, int ntprobes, bool use_tprobes)
{
    if (use_tprobes)
        return tier_probes_match(tprobes, ntprobes, id, target_tier, true, target_tier, NULL);
    if (lp_tier0_codepoint(lp_pg_tier0(), id) >= 0)
        return target_tier == 0;
    if (target_tier == 0)
        return false;
    int16 pt = -1;
    lp_pg_lookup_entity_tiers(id, 1, &pt);
    return pt == target_tier;
}

Datum laplace_hilbert_neighbors(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_hilbert_neighbors", &td);
    if (PG_ARGISNULL(0)) return (Datum)0;
    Geo g = geo_of(PG_GETARG_DATUM(0));
    if (g.type != 1 || g.p.n != 1) ereport(ERROR, (errmsg("laplace_hilbert_neighbors: expected a POINT ZM")));
    lp_coord anchor_c;
    lp_coord_trunc(xyzm(&g), &anchor_c);
    int64 anchor_key = (int64)lp_hilbert_key(lp_hilbert4(&anchor_c));

    bool has_excl = (PG_NARGS() > 1 && !PG_ARGISNULL(1));
    lp_id excl = {0};
    if (has_excl) memcpy(excl.b, PG_GETARG_POINTER(1), sizeof(lp_id));
    int32 k = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 16;
    int16 tier = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_INT16(3) : 0;
    if (k <= 0) return (Datum)0;
    if ((Size)k + 1 > MaxAllocSize / sizeof(HilbertNeighbor))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                        errmsg("requested Hilbert neighborhood exceeds addressable memory")));

    Oid target = lp_pg_relation("entity");
    const char *cols[] = { "id", "hilbert" };
    const char *col = NULL;
    Relation parent = lp_pg_read_parent(target, &col, cols, 2);
    if (tier < 0) ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                                  errmsg("laplace_hilbert_neighbors: target_tier must be nonnegative")));
    Oid parent_index = get_relname_relid(tier ? "entity_hilbert" : "entity_atom_hilbert", RelationGetNamespace(parent));
    if (!OidIsValid(parent_index))
        ereport(ERROR, (errmsg("laplace_hilbert_neighbors: missing Hilbert index; reconcile the extension")));
    table_close(parent, NoLock);

    const Oid *parts = NULL;
    int nparts = lp_pg_canonical_partitions("entity", &parts, NULL, NULL, NULL);
    Snapshot snap = GetActiveSnapshot();

    HilbertNeighbor *upper = palloc((Size)k * sizeof(*upper));
    HilbertNeighbor *lower = palloc((Size)(k + 1) * sizeof(*lower));
    int n_upper = 0, n_lower = 0;
    bool has_tie = false;
    int64 tie_key = 0;
    HilbertNeighbor *tie_rows = NULL;
    int n_tie = 0;
    TierPartProbe *tprobes = NULL;
    int ntprobes = 0;
    bool use_tprobes = (tier > 0) ? tier_probes_open(tier, true, tier, snap, &tprobes, &ntprobes) : false;

    PG_TRY(); {
    for (int p = 0; p < nparts; p++) {
        CHECK_FOR_INTERRUPTS();
        Relation part = table_open(parts[p], AccessShareLock);
        AttrNumber a_id = get_attnum(parts[p], "id");
        AttrNumber a_hilb = get_attnum(parts[p], "hilbert");
        Relation idx = hilbert_index(part, parent_index, a_hilb, a_id);
        bool index_only = (idx->rd_index && idx->rd_index->indnkeyatts >= 2 &&
                           idx->rd_index->indkey.values[0] == a_hilb &&
                           idx->rd_index->indkey.values[1] == a_id &&
                           index_can_return(idx, 1) && index_can_return(idx, 2));
        TupleTableSlot *slot = table_slot_create(part, NULL);
        Buffer vmbuffer = InvalidBuffer;

        ScanKeyData sk[1];
        ScanKeyEntryInitialize(&sk[0], 0, 1, BTGreaterEqualStrategyNumber, INT8OID,
                               idx->rd_indcollation[0], F_INT8GE, Int64GetDatum(anchor_key));
        IndexScanDesc scan = index_beginscan(part, idx, snap, NULL, 1, 0);
        if (index_only) scan->xs_want_itup = true;
        index_rescan(scan, sk, 1, NULL, 0);
        if (index_only) {
            ItemPointer tid;
            while ((tid = index_getnext_tid(scan, ForwardScanDirection)) != NULL) {
                CHECK_FOR_INTERRUPTS();
                if (!VM_ALL_VISIBLE(part, ItemPointerGetBlockNumber(tid), &vmbuffer)) {
                    if (!index_fetch_heap(scan, slot)) continue;
                    ExecClearTuple(slot);
                }
                bool ni = true, nh = true;
                Datum dh = index_getattr(scan->xs_itup, 1, scan->xs_itupdesc, &nh);
                Datum di = index_getattr(scan->xs_itup, 2, scan->xs_itupdesc, &ni);
                if (!ni && !nh) {
                    HilbertNeighbor cand = { .hilbert = DatumGetInt64(dh) };
                    memcpy(cand.id.b, DatumGetPointer(di), sizeof(lp_id));
                    if (has_excl && lp_id_eq(&cand.id, &excl)) continue;
                    if (n_upper >= k && cmp_hilb_asc(&cand, &upper[k - 1]) >= 0) break;
                    if (!hilb_cand_matches_tier(&cand.id, tier, tprobes, ntprobes, use_tprobes)) continue;
                    insert_hilb_topk(upper, &n_upper, k, &cand, false);
                }
            }
        } else {
            while (index_getnext_slot(scan, ForwardScanDirection, slot)) {
                CHECK_FOR_INTERRUPTS();
                bool ni = true, nh = true;
                Datum di = slot_getattr(slot, a_id, &ni);
                Datum dh = slot_getattr(slot, a_hilb, &nh);
                if (!ni && !nh) {
                    HilbertNeighbor cand = { .hilbert = DatumGetInt64(dh) };
                    memcpy(cand.id.b, DatumGetPointer(di), sizeof(lp_id));
                    if (has_excl && lp_id_eq(&cand.id, &excl)) { ExecClearTuple(slot); continue; }
                    if (n_upper >= k && cmp_hilb_asc(&cand, &upper[k - 1]) >= 0) { ExecClearTuple(slot); break; }
                    if (!hilb_cand_matches_tier(&cand.id, tier, tprobes, ntprobes, use_tprobes)) { ExecClearTuple(slot); continue; }
                    insert_hilb_topk(upper, &n_upper, k, &cand, false);
                }
                ExecClearTuple(slot);
            }
        }

        ScanKeyEntryInitialize(&sk[0], 0, 1, BTLessStrategyNumber, INT8OID,
                               idx->rd_indcollation[0], F_INT8LT, Int64GetDatum(anchor_key));
        index_rescan(scan, sk, 1, NULL, 0);
        if (index_only) {
            ItemPointer tid;
            while ((tid = index_getnext_tid(scan, BackwardScanDirection)) != NULL) {
                CHECK_FOR_INTERRUPTS();
                if (!VM_ALL_VISIBLE(part, ItemPointerGetBlockNumber(tid), &vmbuffer)) {
                    if (!index_fetch_heap(scan, slot)) continue;
                    ExecClearTuple(slot);
                }
                bool ni = true, nh = true;
                Datum dh = index_getattr(scan->xs_itup, 1, scan->xs_itupdesc, &nh);
                Datum di = index_getattr(scan->xs_itup, 2, scan->xs_itupdesc, &ni);
                if (!ni && !nh) {
                    HilbertNeighbor cand = { .hilbert = DatumGetInt64(dh) };
                    memcpy(cand.id.b, DatumGetPointer(di), sizeof(lp_id));
                    if (has_excl && lp_id_eq(&cand.id, &excl)) continue;
                    if (n_lower >= k + 1 && cmp_hilb_desc(&cand, &lower[k]) >= 0) break;
                    if (!hilb_cand_matches_tier(&cand.id, tier, tprobes, ntprobes, use_tprobes)) continue;
                    insert_hilb_topk(lower, &n_lower, k + 1, &cand, true);
                }
            }
        } else {
            while (index_getnext_slot(scan, BackwardScanDirection, slot)) {
                CHECK_FOR_INTERRUPTS();
                bool ni = true, nh = true;
                Datum di = slot_getattr(slot, a_id, &ni);
                Datum dh = slot_getattr(slot, a_hilb, &nh);
                if (!ni && !nh) {
                    HilbertNeighbor cand = { .hilbert = DatumGetInt64(dh) };
                    memcpy(cand.id.b, DatumGetPointer(di), sizeof(lp_id));
                    if (has_excl && lp_id_eq(&cand.id, &excl)) { ExecClearTuple(slot); continue; }
                    if (n_lower >= k + 1 && cmp_hilb_desc(&cand, &lower[k]) >= 0) { ExecClearTuple(slot); break; }
                    if (!hilb_cand_matches_tier(&cand.id, tier, tprobes, ntprobes, use_tprobes)) { ExecClearTuple(slot); continue; }
                    insert_hilb_topk(lower, &n_lower, k + 1, &cand, true);
                }
                ExecClearTuple(slot);
            }
        }

        if (vmbuffer != InvalidBuffer) ReleaseBuffer(vmbuffer);
        index_endscan(scan);
        ExecDropSingleTupleTableSlot(slot);
        index_close(idx, NoLock);
        table_close(part, NoLock);
    }

    has_tie = (n_lower == k + 1 && lower[k - 1].hilbert == lower[k].hilbert);
    tie_key = has_tie ? lower[k - 1].hilbert : 0;
    tie_rows = has_tie ? palloc((Size)k * sizeof(*tie_rows)) : NULL;
    n_tie = 0;

    if (has_tie) {
        for (int p = 0; p < nparts; p++) {
            CHECK_FOR_INTERRUPTS();
            Relation part = table_open(parts[p], AccessShareLock);
            AttrNumber a_id = get_attnum(parts[p], "id");
            AttrNumber a_hilb = get_attnum(parts[p], "hilbert");
            Relation idx = hilbert_index(part, parent_index, a_hilb, a_id);
            bool index_only = (idx->rd_index && idx->rd_index->indnkeyatts >= 2 &&
                               idx->rd_index->indkey.values[0] == a_hilb &&
                               idx->rd_index->indkey.values[1] == a_id &&
                               index_can_return(idx, 1) && index_can_return(idx, 2));
            TupleTableSlot *slot = table_slot_create(part, NULL);
            Buffer vmbuffer = InvalidBuffer;

            ScanKeyData sk[1];
            ScanKeyEntryInitialize(&sk[0], 0, 1, BTEqualStrategyNumber, INT8OID,
                                   idx->rd_indcollation[0], F_INT8EQ, Int64GetDatum(tie_key));
            IndexScanDesc scan = index_beginscan(part, idx, snap, NULL, 1, 0);
            if (index_only) scan->xs_want_itup = true;
            index_rescan(scan, sk, 1, NULL, 0);
            if (index_only) {
                ItemPointer tid;
                while ((tid = index_getnext_tid(scan, ForwardScanDirection)) != NULL) {
                    CHECK_FOR_INTERRUPTS();
                    if (!VM_ALL_VISIBLE(part, ItemPointerGetBlockNumber(tid), &vmbuffer)) {
                        if (!index_fetch_heap(scan, slot)) continue;
                        ExecClearTuple(slot);
                    }
                    bool ni = true, nh = true;
                    Datum dh = index_getattr(scan->xs_itup, 1, scan->xs_itupdesc, &nh);
                    Datum di = index_getattr(scan->xs_itup, 2, scan->xs_itupdesc, &ni);
                    if (!ni && !nh) {
                        HilbertNeighbor cand = { .hilbert = DatumGetInt64(dh) };
                        memcpy(cand.id.b, DatumGetPointer(di), sizeof(lp_id));
                        if (has_excl && lp_id_eq(&cand.id, &excl)) continue;
                        if (n_tie >= k && cmp_hilb_asc(&cand, &tie_rows[k - 1]) >= 0) break;
                        if (!hilb_cand_matches_tier(&cand.id, tier, tprobes, ntprobes, use_tprobes)) continue;
                        insert_hilb_topk(tie_rows, &n_tie, k, &cand, false);
                    }
                }
            } else {
                while (index_getnext_slot(scan, ForwardScanDirection, slot)) {
                    CHECK_FOR_INTERRUPTS();
                    bool ni = true, nh = true;
                    Datum di = slot_getattr(slot, a_id, &ni);
                    Datum dh = slot_getattr(slot, a_hilb, &nh);
                    if (!ni && !nh) {
                        HilbertNeighbor cand = { .hilbert = DatumGetInt64(dh) };
                        memcpy(cand.id.b, DatumGetPointer(di), sizeof(lp_id));
                        if (has_excl && lp_id_eq(&cand.id, &excl)) { ExecClearTuple(slot); continue; }
                        if (n_tie >= k && cmp_hilb_asc(&cand, &tie_rows[k - 1]) >= 0) { ExecClearTuple(slot); break; }
                        if (!hilb_cand_matches_tier(&cand.id, tier, tprobes, ntprobes, use_tprobes)) { ExecClearTuple(slot); continue; }
                        insert_hilb_topk(tie_rows, &n_tie, k, &cand, false);
                    }
                    ExecClearTuple(slot);
                }
            }
            if (vmbuffer != InvalidBuffer) ReleaseBuffer(vmbuffer);
            index_endscan(scan);
            ExecDropSingleTupleTableSlot(slot);
            index_close(idx, NoLock);
            table_close(part, NoLock);
        }
    }
    } PG_FINALLY(); {
        tier_probes_close(tprobes, ntprobes);
    } PG_END_TRY();

    for (int i = 0; i < n_upper; i++) {
        Datum v[3] = { id_datum(&upper[i].id), Int64GetDatum(upper[i].hilbert), Int64GetDatum(anchor_key) };
        bool nl[3] = { false, false, false };
        set_put(fcinfo, ts, td, v, nl);
        pfree(DatumGetPointer(v[0]));
    }
    int lower_keep = Min(n_lower, k);
    int lower_emitted = 0;
    for (int i = 0; i < lower_keep; i++) {
        if (has_tie && lower[i].hilbert == tie_key) continue;
        lower_emitted++;
        Datum v[3] = { id_datum(&lower[i].id), Int64GetDatum(lower[i].hilbert), Int64GetDatum(anchor_key) };
        bool nl[3] = { false, false, false };
        set_put(fcinfo, ts, td, v, nl);
        pfree(DatumGetPointer(v[0]));
    }
    for (int i = 0; i < Min(n_tie, lower_keep - lower_emitted); i++) {
        Datum v[3] = { id_datum(&tie_rows[i].id), Int64GetDatum(tie_rows[i].hilbert), Int64GetDatum(anchor_key) };
        bool nl[3] = { false, false, false };
        set_put(fcinfo, ts, td, v, nl);
        pfree(DatumGetPointer(v[0]));
    }

    if (tie_rows) pfree(tie_rows);
    pfree(upper);
    pfree(lower);
    return (Datum)0;
}

typedef struct {
    lp_id id;
    double c[4];
    int64 hilbert;
    int32 path_len;
    bool found;
} ConstellationPick;

static void constellation_path_len(const lp_id *id, Datum path, Datum mask, void *context)
{
    (void)mask;
    lp_idmap *lens = context;
    Geo g = geo_of(path);
    int32 len = (int32)Min((size_t)PG_INT32_MAX, lp_path_len(g.p));
    *(int32 *)lp_idmap_get(lens, id, NULL) = len;
}

static void constellation_stride_id(int32 i, int32 n, lp_id *out)
{
    memset(out->b, 0, sizeof(out->b));
    if (i <= 0 || n <= 0) return;
    unsigned __int128 num = ((unsigned __int128)(uint32)i) << 64;
    uint64 hi = (uint64)(num / (uint32)n);
    uint64 rem = (uint64)(num % (uint32)n);
    uint64 lo = (uint64)((((unsigned __int128)rem) << 64) / (uint32)n);
    lp_put_be(out->b, hi, 8);
    lp_put_be(out->b + 8, lo, 8);
}

/* Direct-AM equi-width BLAKE3 identity-stride constellation sampler over entity pkeys (100% inside B^4). */
PG_FUNCTION_INFO_V1(laplace_constellation_sample);
Datum laplace_constellation_sample(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_constellation_sample", &td);
    int32 n = PG_ARGISNULL(0) ? 64 : PG_GETARG_INT32(0);
    if (n < 0) n = 0;
    if (n > 1024) n = 1024;
    if (n == 0) return (Datum)0;

    Oid target = lp_pg_relation("entity");
    const char *cols[] = { "id", "coord", "hilbert" }, *col = NULL;
    Relation parent = lp_pg_read_parent(target, &col, cols, 3);
    Oid native_id = get_atttype(target, get_attnum(target, "id"));
    AttrNumber parent_id_att = get_attnum(target, "id");
    PartitionKey pkey = RelationGetPartitionKey(parent);
    PartitionDesc pdesc = pkey ? RelationGetPartitionDesc(parent, true) : NULL;
    bool by_id_range = (pkey && pdesc && pkey->strategy == PARTITION_STRATEGY_RANGE &&
                        pkey->partnatts == 1 && pkey->partattrs[0] == parent_id_att);

    const Oid *parts = NULL, *pks = NULL;
    int nparts = lp_pg_canonical_partitions("entity", &parts, &pks, NULL, NULL);
    Snapshot snap = GetActiveSnapshot();

    typedef struct {
        Relation part, idx;
        TupleTableSlot *slot;
        IndexScanDesc scan;
        Oid part_oid;
        RegProcedure ge_proc;
        AttrNumber a_id, a_coord, a_hilb;
    } IdPart;
    IdPart *hp = palloc0((Size)nparts * sizeof(*hp));
    int *ordered = palloc(sizeof(int) * (Size)(nparts > 0 ? nparts : 1));
    int n_ordered = 0;
    ConstellationPick *picks = palloc0((Size)n * sizeof(*picks));
    lp_idmap *seen = lp_idmap_new();
    lp_idmap *lens = lp_idmap_sized(sizeof(int32));
    lp_vec(lp_id) distinct_ids = {0};

    PG_TRY();
    {
        for (int p = 0; p < nparts; p++) {
            hp[p].part_oid = parts[p];
            Relation part = table_open(parts[p], AccessShareLock);
            if (RelationGetNumberOfBlocks(part) == 0) {
                table_close(part, NoLock);
                continue;
            }
            hp[p].part = part;
            hp[p].a_id = get_attnum(parts[p], "id");
            hp[p].a_coord = get_attnum(parts[p], "coord");
            hp[p].a_hilb = get_attnum(parts[p], "hilbert");
            Oid idx_oid = (pks && OidIsValid(pks[p])) ? pks[p] : find_btree_on(part, hp[p].a_id, 1, InvalidAttrNumber);
            if (!OidIsValid(idx_oid))
                ereport(ERROR, (errmsg("laplace_constellation_sample: entity partition missing (id) unique index")));
            hp[p].idx = index_open(idx_oid, AccessShareLock);
            Oid ge_op = get_opfamily_member(hp[p].idx->rd_opfamily[0], native_id, native_id, BTGreaterEqualStrategyNumber);
            if (!OidIsValid(ge_op))
                ereport(ERROR, (errmsg("laplace_constellation_sample: entity (id) index missing >= operator")));
            hp[p].ge_proc = get_opcode(ge_op);
            hp[p].slot = table_slot_create(hp[p].part, NULL);
            hp[p].scan = index_beginscan(hp[p].part, hp[p].idx, snap, NULL, 1, 0);
        }

        if (by_id_range && pdesc->boundinfo && pdesc->boundinfo->ndatums >= 2) {
            PartitionBoundInfo bi = pdesc->boundinfo;
            for (int b = 0; b + 1 < bi->ndatums; b++) {
                int pi = bi->indexes[b + 1];
                if (pi < 0 || pi >= pdesc->nparts) continue;
                Oid poid = pdesc->oids[pi];
                for (int p = 0; p < nparts; p++) {
                    if (hp[p].part_oid == poid) {
                        ordered[n_ordered++] = p;
                        break;
                    }
                }
            }
        }
        if (n_ordered == 0) {
            for (int p = 0; p < nparts; p++) ordered[n_ordered++] = p;
        }

        for (int32 i = 0; i < n; i++) {
            CHECK_FOR_INTERRUPTS();
            lp_id lo_id, hi_id;
            constellation_stride_id(i, n, &lo_id);
            bool has_hi = (i + 1 < n);
            if (has_hi) constellation_stride_id(i + 1, n, &hi_id);

            int start_k = 0;
            if (by_id_range) {
                Oid start_oid = lp_pg_enrichment_partition(target, pkey, pdesc, PointerGetDatum(&lo_id));
                for (int k = 0; k < n_ordered; k++) {
                    if (hp[ordered[k]].part_oid == start_oid) { start_k = k; break; }
                }
            }

            ConstellationPick best = { .found = false };
            for (int k = start_k; k < n_ordered; k++) {
                int p = ordered[k];
                if (!hp[p].scan) continue;
                ScanKeyData sk;
                ScanKeyEntryInitialize(&sk, 0, 1, BTGreaterEqualStrategyNumber, native_id,
                                       hp[p].idx->rd_indcollation[0], hp[p].ge_proc, PointerGetDatum(&lo_id));
                index_rescan(hp[p].scan, &sk, 1, NULL, 0);
                bool done_bucket = false;
                while (index_getnext_slot(hp[p].scan, ForwardScanDirection, hp[p].slot)) {
                    bool ni = true, nc = true, nh = true;
                    Datum di = slot_getattr(hp[p].slot, hp[p].a_id, &ni);
                    Datum dc = slot_getattr(hp[p].slot, hp[p].a_coord, &nc);
                    Datum dh = slot_getattr(hp[p].slot, hp[p].a_hilb, &nh);
                    if (ni || nc || nh) { ExecClearTuple(hp[p].slot); continue; }
                    lp_id cid;
                    memcpy(cid.b, DatumGetPointer(di), sizeof(lp_id));
                    if (has_hi && memcmp(cid.b, hi_id.b, sizeof(lp_id)) >= 0) {
                        ExecClearTuple(hp[p].slot);
                        if (by_id_range) done_bucket = true;
                        break;
                    }
                    if (!best.found || memcmp(cid.b, best.id.b, sizeof(lp_id)) < 0) {
                        const double *pt = point_of(dc);
                        best.id = cid;
                        memcpy(best.c, pt, sizeof(best.c));
                        best.hilbert = DatumGetInt64(dh);
                        best.found = true;
                    }
                    ExecClearTuple(hp[p].slot);
                    if (by_id_range) done_bucket = true;
                    break;
                }
                if (done_bucket) break;
            }

            if (best.found) {
                bool fresh = false;
                lp_idmap_put(seen, &best.id, &fresh);
                if (fresh) {
                    picks[i] = best;
                    lp_push(&distinct_ids, best.id);
                }
            }
        }

        if (distinct_ids.n > 0)
            lp_pg_lookup_paths(distinct_ids.v, distinct_ids.n, false, constellation_path_len, lens);

        int32 ord = 0;
        for (int32 i = 0; i < n; i++) {
            if (!picks[i].found) continue;
            ord++;
            const ConstellationPick *pk = &picks[i];
            int32 *pl = lp_idmap_lookup(lens, &pk->id);
            int32 plen = pl ? *pl : 0;
            double r = sqrt(((pk->c[0] * pk->c[0] + pk->c[1] * pk->c[1]) + pk->c[2] * pk->c[2]) + pk->c[3] * pk->c[3]);
            Datum v[9] = {
                Int32GetDatum(ord),
                id_datum(&pk->id),
                Float8GetDatum(pk->c[0]),
                Float8GetDatum(pk->c[1]),
                Float8GetDatum(pk->c[2]),
                Float8GetDatum(pk->c[3]),
                Float8GetDatum(r),
                Int32GetDatum(plen),
                Int64GetDatum(pk->hilbert)
            };
            bool nl[9] = { false };
            set_put(fcinfo, ts, td, v, nl);
            pfree(DatumGetPointer(v[1]));
        }
    }
    PG_FINALLY();
    {
        for (int p = 0; p < nparts; p++) {
            if (hp[p].scan) index_endscan(hp[p].scan);
            if (hp[p].slot) ExecDropSingleTupleTableSlot(hp[p].slot);
            if (hp[p].idx) index_close(hp[p].idx, NoLock);
            if (hp[p].part) table_close(hp[p].part, NoLock);
        }
        table_close(parent, NoLock);
        pfree(ordered);
        pfree(hp);
        pfree(picks);
        lp_vec_free(&distinct_ids);
        lp_idmap_free(seen);
        lp_idmap_free(lens);
    }
    PG_END_TRY();
    return (Datum)0;
}
