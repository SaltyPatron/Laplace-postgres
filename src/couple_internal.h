#ifndef LAPLACE_COUPLE_INTERNAL_H
#define LAPLACE_COUPLE_INTERNAL_H
#include "pg_core.h"
#include "geo.h"
#include "catalog/pg_type.h"
#include "utils/builtins.h"
#include "laplace/consensus.h"
#include "laplace/linalg.h"
#include <math.h>

typedef struct { lp_id entity; Datum path; int16 tier; } Held;
typedef lp_vec(Held) Helds;

static inline bool couple_is_ws_id(const lp_tier0_record *t0, const lp_layout *fl, const lp_field *ws_f, const lp_id *id){
    if (!t0 || !fl || !ws_f) return false;
    int64_t cp = lp_tier0_codepoint(t0, id);
    return cp >= 0 && lp_flags_get(fl, (uint32_t)cp, ws_f) != 0;
}

typedef lp_vec(lp_id) Followers;
typedef struct {
    const lp_tier0_record *t0;
    const lp_layout *flags;
    const lp_field *white;
    lp_idmap *blanks, *checked;
} LexicalSkip;

static inline bool skip_whitespace(void *ctx, const lp_id *id){
    const LexicalSkip *s = ctx;
    return couple_is_ws_id(s->t0, s->flags, s->white, id) || lp_idmap_find(s->blanks, id) >= 0;
}

static inline size_t couple_path_successors(lp_path p, const lp_id *phrase, size_t np,
                                            LexicalSkip *skip, Followers *out, bool *reaches_end){
    size_t count = lp_path_follows_ex(p, phrase, np, skip ? skip_whitespace : NULL, skip,
                                      out->v, out->cap, reaches_end);
    if (count > out->cap) {
        lp_vec_reserve(out, count);
        count = lp_path_follows_ex(p, phrase, np, skip ? skip_whitespace : NULL, skip,
                                   out->v, out->cap, reaches_end);
    }
    return count;
}

typedef struct { Helds *dst; bool is_hub; MemoryContext keepctx; } ForwardSegCtx;
void lp_pg_forward_seg_hit(const PgHolderHit *hit, void *context);

typedef struct {
    int64 paths,runs;
    lp_idmap *counts;
} SuffixCounts;

typedef struct {
    const lp_id *ids;
    PgWitnessBatch *proofs;
    const int16 *tiers;
    int n,start;
    SuffixCounts *suffix;
    lp_idmap *via_layout;
    lp_idmap *wanted;
    uint64 epoch;
    Followers out;
    MemoryContext owner,batch;
    Helds pending;
    size_t window,bytes;
    LexicalSkip *skip;
    lp_idmap *observed,*ascend,*direct;
    FunctionCallInfo ordered;
    Tuplestorestate *ordered_rows;
    TupleDesc ordered_desc;
} SuffixScan;

void lp_pg_observed_successor(SuffixScan *scan, const lp_id *id, int32 span, int64 times);
void lp_pg_scan_suffixes(SuffixScan *scan, int16 floor);

#endif
