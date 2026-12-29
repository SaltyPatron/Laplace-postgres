/* Internal shared types and cross-TU helpers for zero-SPI Native C query,
 * converse-intent, walk/forward trace, source roster, and prompt-language operators. */
#ifndef LAPLACE_PG_QUERY_OPS_INTERNAL_H
#define LAPLACE_PG_QUERY_OPS_INTERNAL_H

#include "pg_core.h"
#include "geo.h"
#include "catalog/pg_type.h"
#include "lib/stringinfo.h"
#include "utils/builtins.h"
#include <ctype.h>
#include <math.h>
#include <string.h>

static inline double lp_pg_q_conf(double rating, double deviation)
{
    lp_rating r = { rating, deviation, LP_GLICKO_VOLATILITY };
    return lp_confidence(&r, LP_QUERY_CONFIDENCE_K);
}

typedef struct {
    lp_id p0, p1, p2;
    uint64 nparts;
} QPath3;

typedef lp_vec(lp_id) QIdVec;

typedef struct {
    lp_id claim;
    lp_id subj, rel, obj;
    uint64 nparts;
    double rating, deviation, volatility, conf;
    int64 matches;
    int src_idx;
    bool local;
} QClaimRow;
typedef lp_vec(QClaimRow) QClaimVec;

typedef struct {
    QClaimVec rows;
    lp_id id_member;
    PgRoutes *routes;
    const lp_highway *hw;
    const lp_id *anchors;
    bool filter_structural;
} QClaimCollect;

typedef struct {
    lp_id from;
    lp_id claim;
    lp_id rel;
    double rating;
    double deviation;
    double volatility;
    int64 matches;
    double chain_confidence;
    bool has_relation;
    bool forward_edge;
    bool terminal;
} QPullMeta;

typedef struct {
    double c[4];
    bool has;
} QCoord4;

typedef struct {
    int hops;
    double cost;
    lp_id id;
} QTraceOrder;

lp_id *lp_pg_q_parse_bytea_ids(ArrayType *arr, int *out_n, const char *fn);
int lp_pg_q_text_ids_from_names(const char *const *names, size_t count, lp_id *out);
bool lp_pg_q_hex_to_id(const char *hex, int len, lp_id *out);
void lp_pg_q_path3_visit(const lp_id *id, Datum path, Datum mask, void *ctx);
void lp_pg_q_claim_hit(const PgClaimHit *hit, void *ctx);
void lp_pg_q_expand_lang_codes(const char *lang, int lang_len, lp_idmap *out_set);
void lp_pg_q_expand_lexical_seeds(const lp_id *topic, const lp_idmap *lang_set,
                                  lp_idmap *out_seeds);
void lp_pg_q_build_context_boost(const lp_id *ctx_ids, int n_ctx, lp_idmap *boost_map);
double lp_pg_q_ctx_score(lp_idmap *boost_map, const lp_id *id);
void lp_pg_q_resolve_labels_with_ili(const lp_id *ids, size_t n, const char *lang, int lang_len,
                                     int32 max_text, MemoryContext ctx,
                                     lp_idmap *lmap, lp_idmap *ili_map);
const char *lp_pg_q_best_label(const lp_id *id, lp_idmap *lmap, lp_idmap *ili_map,
                               char hex_buf[33], int *out_len);
lp_id *lp_pg_q_parse_bands_and_rel(ArrayType *bands_arr, const char *rel_str, int rel_len,
                                   const char *fn, int *out_n);
void lp_pg_q_coord_visit(int64 ord, const lp_id *id, int16 tier, Datum coord, int64 hilbert, void *ctx);
int lp_pg_q_reconstruct_chain(const lp_frontier *f, lp_idmap *meta_map, const lp_id *leaf,
                              lp_id **chain_out, lp_id **claims_out,
                              bool *all_forward, double *min_rating, double *min_dev, int64 *last_matches);
typedef struct {
    lp_frontier *frontier;
    lp_idmap *meta;
    lp_id *ids;
    int64 count;
} QHalfPath;
void lp_pg_q_half_paths(lp_idmap *seeds, int hops, const lp_id *mids, int nmids, QHalfPath *out);
void lp_pg_q_free_half(QHalfPath *half);
#define LP_LEGACY_PULL_TAX 0.25
void lp_pg_q_run_frontier_pull(const lp_id *seeds, int nseeds, const lp_id *goals, int ngoals,
                               int max_hops, int64 fan, bool use_geometry,
                               const lp_id *middles, int nmiddles, bool require_directed, double tax,
                               lp_frontier **out_f, lp_idmap **out_meta,
                               lp_id **out_closed, int64 *out_nclosed);
char *lp_pg_q_format_chain_string(const lp_id *chain, int n_nodes, lp_idmap *lmap, lp_idmap *ili_map,
                                  MemoryContext ctx, int *out_len);

#endif
