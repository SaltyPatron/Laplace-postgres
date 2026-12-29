#ifndef LAPLACE_READ_OPS_NAMES_H
#define LAPLACE_READ_OPS_NAMES_H
#include "read_ops_internal.h"

enum {
    BROWSE_KIND_EXACT = 0,
    BROWSE_KIND_CASE_VARIANT = 1,
    BROWSE_KIND_PREFIX = 2,
    BROWSE_KIND_CONSTITUENT = 3,
    BROWSE_KIND_MEMBER = 4,
    BROWSE_KIND_MASK = 5,
    BROWSE_KIND_STANDING = 6,
    BROWSE_KIND_ENTITY = 7
};

typedef struct {
    lp_id id, matched;
    int16 tier;
    int64 mask;
    bool has_standing;
    double rating;
    double deviation, volatility;
    double confidence;
    int64 matches;
    double sal_score;
    int match_kind;
} BrowseCand;

static inline int cmp_browse_cand(const void *a, const void *b)
{
    const BrowseCand *x = a, *y = b;
    if (x->match_kind != y->match_kind) return x->match_kind < y->match_kind ? -1 : 1;
    if (x->sal_score != y->sal_score) return x->sal_score > y->sal_score ? -1 : 1;
    if (x->has_standing != y->has_standing) return x->has_standing ? -1 : 1;
    if (x->has_standing) {
        if (x->confidence != y->confidence) return x->confidence > y->confidence ? -1 : 1;
        if (x->matches != y->matches) return x->matches > y->matches ? -1 : 1;
    }
    if (x->tier != y->tier) return x->tier < y->tier ? -1 : 1;
    return memcmp(x->id.b, y->id.b, sizeof(lp_id));
}

typedef struct {
    bool has_tiers;
    bool want_tier[256];
    int16 max_tier_filter;
    bool has_mask;
    lp_mask want_mask;
    ArrayType *mask_arr;
    bool filter_path;
    lp_mask256 required;
} BrowseFilter;

static inline bool browse_tier_ok(const BrowseFilter *f, int16 tier)
{
    if (!f->has_tiers) return true;
    return tier >= 0 && tier <= 255 && f->want_tier[tier];
}

typedef lp_vec(BrowseCand) BrowsePage;

static inline bool browse_mask_ok(const BrowseFilter *f, int64 mask)
{
    if (!f->has_mask) return true;
    return (((lp_mask)mask) & f->want_mask) != 0;
}

bool lp_pg_browse_filter(FunctionCallInfo fcinfo, BrowseFilter *out);
void lp_pg_browse_names(lp_idmap *seeds, const BrowseFilter *filter, bool discover,
                        const int64 *range, size_t need, BrowsePage *page, int64 *total);
void lp_pg_browse_merge(BrowsePage *page, BrowsePage *pending, const BrowseFilter *filter,
                        size_t need, lp_idmap *standings, int64 *total, bool resolve_tiers);
#endif
