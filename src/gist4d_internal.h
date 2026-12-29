#ifndef LAPLACE_GIST4D_INTERNAL_H
#define LAPLACE_GIST4D_INTERNAL_H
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
/* Copy the four doubles into the caller's scope. Never return a pointer
 * into a detoasted point that has already been released. */
#define point_of(d) point_into((d), (double[4]){0})
static inline const double *point_into(Datum d, double out[4]){
    ScopedGeo g = geo_of(d);
    if (g.type != 1 || g.p.n != 1) ereport(ERROR, (errmsg("laplace_point4d_ops: expected a POINT ZM, not an empty point or a LINESTRING")));
    memcpy(out, xyzm(&g), 4 * sizeof(double));
    return out;
}

static inline void direction_of(const double p[4], double u[4]){
    double n = sqrt(((p[0] * p[0] + p[1] * p[1]) + p[2] * p[2]) + p[3] * p[3]);
    for (int d = 0; d < 4; d++) u[d] = p[d] / n;
}

static inline double angle_of_chord(double c){ double h = c / 2.0; return 2.0 * asin(h > 1.0 ? 1.0 : h); }

typedef struct {
    Relation part;
    Relation idx;
    IndexScanDesc scan;
    TupleTableSlot *slot;
    Buffer vmbuffer;
    AttrNumber a_tier;
    AttrNumber a_mask;
    Oid mask_type;
    Oid ent_type;
    RegProcedure eq_proc;
    Oid eq_coll;
    int16 known_tier;
    bool index_only;
} TierPartProbe;

void lp_pg_tier_probes_close(TierPartProbe *probes, int nprobes);
bool lp_pg_tier_probes_open(int16 min_tier, bool has_max_tier, int16 max_tier, Snapshot snap,
                            TierPartProbe **out_probes, int *out_n);
bool lp_pg_tier_probes_match_masked(TierPartProbe *probes, int nprobes, const lp_id *cid,
                                     int16 min_tier, bool has_max_tier, int16 max_tier,
                                     bool has_mask_filter, const lp_mask256 *req_mask, const lp_mask256 *forbid_mask,
                                     int16 *out_tier);
bool lp_pg_tier_probes_match(TierPartProbe *probes, int nprobes, const lp_id *cid,
                             int16 min_tier, bool has_max_tier, int16 max_tier, int16 *out_tier);

#endif
