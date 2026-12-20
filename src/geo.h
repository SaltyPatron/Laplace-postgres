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

typedef struct { uint32 type; lp_path p; bool owned; } Geo;   /* Any GeometryZM: zero-copy block on POINT/LINESTRING, span-gathered on general ZM */
static inline const double *xyzm(const Geo *g){ return (const double *)g->p.v; }
static inline void geo_free(Geo *g){
    if (g && g->owned && g->p.v) {
        pfree((void *)g->p.v);
        g->p.v = NULL;
        g->p.n = 0;
        g->owned = false;
    }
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
        if ((Pointer)g != DatumGetPointer(d)) pfree(g);
        return r;
    }
    memcpy(&n, p + off + 4, 4);
    if ((size_t)n > (total - off - 8u) / 32u) ereport(ERROR, (errmsg("laplace: truncated geometry")));
    r.p = lp_path_block(p + off + 8, n);
    r.owned = false;
    return r;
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
