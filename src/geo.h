/* PostGIS serialized geometry (version 2). The sequential view gathers
 * multipart vertices for walks only. Compare and enrich the complete EWKB. */
#ifndef LAPLACE_PG_GEO_H
#define LAPLACE_PG_GEO_H

#include "postgres.h"
#include "fmgr.h"
#include "varatt.h"
#include "laplace/laplace.h"

#define G2_Z 0x01
#define G2_M 0x02
#define G2_BBOX 0x04
#define G2_GEODETIC 0x08
#define G2_EXTENDED 0x10
#define G2_VERSION 0x40

/* The view can borrow a flat datum, own a detoasted datum, and/or own a
 * gathered multipart vertex span. The vertex pointer of a flat geometry
 * points into the datum, never to the start of its allocation. */
typedef struct { uint32 type; lp_path p; bytea *detoasted; bool owned; } Geo;
static inline const double *xyzm(const Geo *g){ return (const double *)g->p.v; }
static inline void geo_free(Geo *g){
    if (g->owned) pfree((void *)g->p.v);
    if (g->detoasted) pfree(g->detoasted);
    *g = (Geo){0};
}

/* icx/Clang and GCC emit geo_free on every normal scope exit, including
 * return, break and continue. On ERROR PostgreSQL reclaims the context.
 * Release explicitly before resetting an arena in the same scope. */
#define ScopedGeo Geo __attribute__((cleanup(geo_free)))

static inline Datum geo_copy_to(MemoryContext context, Datum d){
    MemoryContext old = MemoryContextSwitchTo(context);
    Datum copy = PointerGetDatum(PG_DETOAST_DATUM_COPY(d));
    MemoryContextSwitchTo(old);
    return copy;
}

Geo lp_pg_geo_general_zm(Datum d, uint32 root_type);
bool lp_pg_geo_visit(Datum d, lp_ewkb_span_fn visit, void *ctx);

static inline Geo geo_of(Datum d){
    bytea *g = (bytea *)PG_DETOAST_DATUM(d); const uint8 *p = (const uint8 *)g; Geo r; uint32 n;
    size_t total = (size_t)VARSIZE(g);
    if (total < 8u) ereport(ERROR, (errmsg("laplace: truncated geometry header")));
    uint8 flags = p[7];
    if (!(flags & G2_VERSION)) ereport(ERROR, (errmsg("laplace: expected a PostGIS geometry in serialization version 2")));
    if (!(flags & G2_Z) || !(flags & G2_M)) ereport(ERROR, (errmsg("laplace: expected a geometry with Z and M")));
    size_t off = 8;
    if (flags & G2_EXTENDED) off += 8;
    if (flags & G2_BBOX) off += (flags & G2_GEODETIC) ? 6 * sizeof(float) : 2 * 4 * sizeof(float);
    if (off + 8u > total) ereport(ERROR, (errmsg("laplace: truncated geometry")));
    memcpy(&r.type, p + off, 4);
    if (r.type != 1 && r.type != 2) {
        r = lp_pg_geo_general_zm(PointerGetDatum(g), r.type);
        r.detoasted = (Pointer)g != DatumGetPointer(d) ? g : NULL;
        return r;
    }
    memcpy(&n, p + off + 4, 4);
    if ((size_t)n > (total - off - 8u) / 32u) ereport(ERROR, (errmsg("laplace: truncated geometry")));
    r.p = lp_path_block(p + off + 8, n);
    r.detoasted = (Pointer)g != DatumGetPointer(d) ? g : NULL;
    r.owned = false;
    return r;
}

static inline uint64 geo_length(Datum d){
    ScopedGeo g = geo_of(d);
    return lp_path_len(g.p);
}

/* A claim predicate occupies logical slot two of arity >= 3 with plain
 * predicate role (said == 0). Aligned lexical-layer slots carry LP_SAID_TUPLE
 * and are not relation predicates (Laplace-Engine#197 / Laplace-postgres#61). */
static inline bool geo_has_predicate(lp_path path){
    if (!path.n) return false;
    uint64 arity = 0;
    for (size_t i = 0; i < path.n && arity < 3; i++) arity += lp_path_run(path, i);
    if (arity < 3) return false;
    size_t pred_v = lp_path_run(path, 0) >= 2 ? 0 : 1;
    return lp_path_said(path, pred_v) == 0;
}

/* Four doubles per resolved vertex. Refuse an unrepresentable PostgreSQL
 * value before allocating scratch space or narrowing its point count. */
static inline size_t curve_length(lp_path p){
    uint64 n=lp_path_len(p);
    if (n>(MaxAllocSize-VARHDRSZ-9)/(4*sizeof(double)))
        ereport(ERROR,(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),errmsg("laplace: realized curve exceeds PostgreSQL value size")));
    return (size_t)n;
}

#endif
