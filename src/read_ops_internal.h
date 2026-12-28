/* Shared types and cross-TU helpers for zero-SPI read operators
 * (laplace_response_field, laplace_leaderboard, laplace_browse_entities). */
#ifndef LAPLACE_PG_READ_OPS_INTERNAL_H
#define LAPLACE_PG_READ_OPS_INTERNAL_H

#include "pg_core.h"
#include "geo.h"
#include "access/genam.h"
#include "access/gin.h"
#include "access/gin_private.h"
#include "access/htup_details.h"
#include "access/skey.h"
#include "access/stratnum.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/xact.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_index.h"
#include "catalog/pg_type.h"
#include "lib/stringinfo.h"
#include "nodes/tidbitmap.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include <ctype.h>
#include <math.h>

static inline double lp_pg_ro_standing_confidence(double rating, double deviation)
{
    lp_rating r = { rating, deviation, LP_GLICKO_VOLATILITY };
    return lp_confidence(&r, 2.0);
}

static inline Datum lp_pg_ro_id_bytea_datum(const lp_id *id)
{
    return PointerGetDatum(bytes_datum(id->b, sizeof(lp_id)));
}

typedef struct {
    lp_id claim;
    double rating;
    double deviation;
    double volatility;
    double confidence;
    int64 matches;
} StandingRow;
typedef lp_vec(StandingRow) StandingRowVec;

typedef struct {
    Relation part;
    Relation idx;
    TupleTableSlot *slot;
    IndexScanDesc iscan;
    AttrNumber a_claim, a_rating, a_dev, a_vol, a_matches;
    StandingRow *fallback_rows;
    size_t fallback_n;
    size_t fallback_pos;
    bool use_fallback;
    struct PgBandPostings *bands;
    const uint32 *remaining;
    uint32 membership;
    uint64 visited, qualified, visible;
    StandingRow cur;
    bool active;
} StandingPartCursor;

typedef struct {
    StandingPartCursor *parts;
    int nparts;
    int advance;
    uint32 membership;
    bool by_matches;
    int64 min_matches;
    MemoryContext ctx;
} StandingMerge;

typedef struct {
    int seed_idx;
    lp_id claim;
    lp_id target;
    lp_id relation;
    double rating;
    double deviation;
    double volatility;
    double confidence;
    int64 matches;
    bool outbound;
    bool assignment;
    int16 lang_tier; /* 2 = preferred lang, 1 = neutral, 0 = foreign lang */
} RfRawStrand;

typedef struct {
    const lp_id *anchors;
    int nanchors;
    PgRoutes *properties;
    lp_id membership;
    bool has_membership;
    lp_vec(RfRawStrand) hits;
} RfStrandCollect;

typedef struct {
    lp_id claim;
    lp_id trunk;
} RfAttPair;

typedef struct {
    bool active;
    lp_idmap *lang_set;     /* preferred lang ID + ISO-639 equivalents */
    lp_vec(lp_id) code_ids; /* 2..3-char ISO-639 codes for holder probes */
} RfPrefLang;

typedef struct {
    lp_id *v;
    int nv;
    lp_mask mask;
} RfTargetPath;

typedef struct {
    lp_idmap *map; /* lp_id -> RfTargetPath */
    MemoryContext ctx;
} RfTargetPathCollect;

lp_id *lp_pg_ro_bytea_array_to_ids(ArrayType *arr, const char *fn_name, int *out_n);
ArrayType *lp_pg_ro_int32_vec_to_array(const int32 *vals, size_t n);
ArrayType *lp_pg_ro_id_vec_to_bytea_array(const lp_id *ids, size_t n);
void lp_pg_ro_json_append_escaped(StringInfo out, const char *s, int len);

int lp_pg_ro_cmp_standing_row_desc(const void *a, const void *b);
void lp_pg_ro_standing_merge_open(StandingMerge *m, int64 min_matches);
void lp_pg_ro_matches_merge_open(StandingMerge *m, int64 min_matches);
typedef struct PgBandPostings PgBandPostings;
PgBandPostings *lp_pg_band_postings(void);
void lp_pg_band_append(PgBandPostings *set, const lp_id *id, uint32 mask);
void lp_pg_band_cutoff(PgBandPostings *set, int band, int64 matches);
uint32 lp_pg_band_member(PgBandPostings *set, const lp_id *id, uint32 wanted, int64 matches);
void lp_pg_band_consume(PgBandPostings *set, const lp_id *id, uint32 mask);
void lp_pg_band_finish(PgBandPostings *set);
void lp_pg_band_close(PgBandPostings *set);
void lp_pg_ro_band_merge_open(StandingMerge *m,int64 min_matches,PgBandPostings *bands,const uint32 *remaining);
bool lp_pg_ro_standing_merge_next(StandingMerge *m, StandingRow *out);
void lp_pg_ro_standing_merge_close(StandingMerge *m);

typedef struct PgBandFrontier PgBandFrontier;
PgBandFrontier *lp_pg_band_frontier(Oid fn, const int *bands, int n, lp_idmap *predicates,
                                     int tier, int64 minimum, bool by_matches, size_t need);
bool lp_pg_band_restore(PgBandFrontier *frontier, lp_idmap *claims);
void lp_pg_band_publish(PgBandFrontier *frontier, const StandingRowVec *rows, int n);

void lp_pg_ro_strand_hit(const PgClaimHit *hit, void *context);
int lp_pg_ro_cmp_raw_strand(const void *a, const void *b);
int lp_pg_ro_cmp_att_pair(const void *a, const void *b);

int lp_pg_ro_utf8_trunc(const char *s, int len, int32 max_bytes);
bool lp_pg_ro_is_iso_lang_code(const char *s, int len);
bool lp_pg_ro_is_cili_ili_code(const char *s, int len);

void lp_pg_ro_pref_lang_init(RfPrefLang *pl, const char *raw_tag, int raw_len, MemoryContext ctx);
void lp_pg_ro_pref_lang_free(RfPrefLang *pl);
void lp_pg_ro_build_desc_rels(lp_idmap *dst);
void lp_pg_ro_build_lex_rels(lp_idmap *dst);
void lp_pg_ro_target_path_visit(const lp_id *id, Datum path, Datum mask, void *context);
void lp_pg_ro_score_strand_langs(RfRawStrand *hits, size_t nhits,
                                 const RfPrefLang *pl,
                                 const lp_idmap *desc_rels,
                                 const lp_idmap *lex_rels,
                                 const lp_id *id_language,
                                 bool has_id_language,
                                 lp_idmap *tuples);

#endif
