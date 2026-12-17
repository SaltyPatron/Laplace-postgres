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

typedef struct { uint32 type; lp_path p; } Geo;   /* Any GeometryZM: zero-copy block on POINT/LINESTRING, span-gathered on general ZM */
static inline const double *xyzm(const Geo *g){ return (const double *)g->p.v; }

Geo lp_pg_geo_general_zm(Datum d, uint32 root_type);

static inline Geo geo_of(Datum d){
    bytea *g = (bytea *)PG_DETOAST_DATUM(d); const uint8 *p = (const uint8 *)g; Geo r; uint32 n;
    uint8 flags = p[7];
    if (!(flags & G2_VERSION)) ereport(ERROR, (errmsg("laplace: expected a PostGIS geometry in serialization version 2")));
    if (!(flags & G2_Z) || !(flags & G2_M)) ereport(ERROR, (errmsg("laplace: expected a geometry with Z and M")));
    size_t off = 8;
    if (flags & G2_EXTENDED) off += 8;
    if (flags & G2_BBOX) off += (flags & G2_GEODETIC) ? 6 * sizeof(float) : 2 * 4 * sizeof(float);
    memcpy(&r.type, p + off, 4);
    if (r.type != 1 && r.type != 2) {
        r=lp_pg_geo_general_zm(PointerGetDatum(g),r.type);
        if ((Pointer)g!=DatumGetPointer(d)) pfree(g);
        return r;
    }
    memcpy(&n, p + off + 4, 4);
    if (off + 8 + (size_t)n * 32 > (size_t)VARSIZE(g)) ereport(ERROR, (errmsg("laplace: truncated geometry")));
    r.p = lp_path_block(p + off + 8, n);
    return r;
}

#endif
