#ifndef LAPLACE_FACET_INTERNAL_H
#define LAPLACE_FACET_INTERNAL_H
#include "pg_core.h"
#include "geo.h"
#include "catalog/pg_type.h"
#include "lib/stringinfo.h"
#include "utils/builtins.h"
#include <math.h>
#include <string.h>

static inline void facet_json_str(StringInfo out, const char *s, int len)
{
    lp_pg_append_json_escaped(out, s, len);
}

static inline int facet_utf8_trunc(const char *s, int len, int32 max_bytes)
{
    if (max_bytes <= 0 || len <= max_bytes) return len;
    return (int)lp_utf8_truncate(s, (size_t)len, (size_t)max_bytes);
}

static inline lp_id *facet_parse_bytea_ids(ArrayType *arr, int *out_n, const char *fn)
{
    return lp_pg_parse_bytea_ids(arr, out_n, fn, true, true);
}

typedef struct {
    bool has_coord;
    int16 tier;
    double x, y, z, m;
    int64 hilbert;
} FacetCoordEntry;

static inline void facet_coord_visit(int64 ordinal, const lp_id *id, int16 tier, Datum coord, int64 hilbert, void *ctx)
{
    (void)ordinal;
    lp_idmap *cmap = (lp_idmap *)ctx;
    FacetCoordEntry *ce = (FacetCoordEntry *)lp_idmap_get(cmap, id, NULL);
    ce->has_coord = true;
    ce->tier = tier;
    ce->hilbert = hilbert;
    if (coord) {
        ScopedGeo g = geo_of(coord);
        if (g.p.n >= 1) {
            double pts[4] = { 0 };
            memcpy(pts, g.p.v, sizeof(pts));
            ce->x = pts[0]; ce->y = pts[1]; ce->z = pts[2]; ce->m = pts[3];
        }
    }
}

typedef struct {
    bool has_path;
    bool has_claim;
    lp_mask256 mask;
    int32 path_len;
    int32 nparts;
    lp_claim_parts claim;
    lp_vertex *parts;
} FacetPathEntry;

typedef struct {
    lp_idmap *pmap;
    MemoryContext parts_ctx;
} FacetPathCtx;

static inline void facet_path_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    FacetPathCtx *c = (FacetPathCtx *)ctx;
    FacetPathEntry *pe = (FacetPathEntry *)lp_idmap_get(c->pmap, id, NULL);
    pe->has_path = true;
    pe->mask = lp_pg_phys_mask256(mask);
    if (path) {
        ScopedGeo g = geo_of(path);
        size_t plen = lp_path_len(g.p);
        pe->has_claim = lp_claim_decode(g.p, &pe->claim);
        if (c->parts_ctx) {
            if (plen > PG_INT32_MAX)
                ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("facet length exceeds int4 range")));
            pe->path_len = (int32)plen;
            pe->parts = MemoryContextAlloc(c->parts_ctx, sizeof(lp_vertex) * g.p.n);
            pe->nparts = (int32)lp_path_decode(g.p, pe->parts, g.p.n);
        }
        geo_free(&g);
    }
}

typedef struct { lp_id claim, trunk; } FacetAttPair;
static inline int cmp_facet_att_pair(const void *a, const void *b)
{
    const FacetAttPair *x = (const FacetAttPair *)a, *y = (const FacetAttPair *)b;
    int c = memcmp(x->claim.b, y->claim.b, sizeof(lp_id));
    if (c) return c;
    return memcmp(x->trunk.b, y->trunk.b, sizeof(lp_id));
}

typedef struct {
    int64 ord;
    lp_id claim, subj, rel, obj;
    uint32 nparts;
    lp_mask mask;
    double rating, deviation, confidence, priority;
    int64 matches;
} ParsedClaimRow;
typedef lp_vec(ParsedClaimRow) ParsedClaimVec;

/* NULL relations means unrestricted. Callers handle explicit empty sets. */
void lp_pg_facet_select(const lp_id *ids, int n_ids, int16 direction, int32 lim,
                        bool filter_meta, const lp_id *rel, int nrel,
                        const lp_id *excl, int nexcl, const lp_id *member, ParsedClaimVec *kept);

#endif
