/* Internal shared declarations for the GIN containment, holders, claims,
 * upward closure, and trajectory salience subsystem (frontier_gin*.c). */
#pragma once
#include "pg_core.h"
#include "geo.h"
#include "access/relation.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/htup_details.h"
#include "access/genam.h"
#include "access/gin.h"
#include "access/gin_private.h"
#include "access/tupconvert.h"
#include "catalog/namespace.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_class.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_type_d.h"
#include "nodes/makefuncs.h"
#include "nodes/tidbitmap.h"
#include "parser/parse_func.h"
#include "storage/bufmgr.h"
#include "utils/syscache.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "partitioning/partdesc.h"
#include <math.h>
#include <limits.h>

typedef struct { uint64 epoch, held[2]; int head; } HolderKey;
typedef struct { uint64 epoch[2], sent[2], nom_epoch[2], nominated[2]; int head, floor; } ClaimKey;
size_t lp_pg_testimony_bound(const lp_id *scope,size_t count,size_t budget,size_t pages);
bool lp_pg_scope_candidates(Relation paths,const lp_id *operands,int count,
                            const lp_id *scope,int nscope,PresenceKey **result,size_t *size);
bool lp_pg_scope_subgraph(const lp_id *scope,int nscope,size_t budget,
                          PresenceKey **result,size_t *size);
bool lp_pg_scope_downward_set(const lp_id *scope,int nscope,size_t count,lp_idmap *members);
typedef bool (*ContainerVisit)(TupleTableSlot *slot, void *context);
/* Only authorized contributions establish presence. Opposing outcomes
 * may cancel without becoming an empty measurement. */
typedef struct { double contrast; bool present; } PgLoss;
void lp_pg_salience_loss(Oid phys, const lp_id *ids, int n, const int64 *df,
                         const lp_id *scope, int nscope, const lp_id *exclude, int nexclude,
                         bool claim_endpoints, PgLoss *contrast);

/* A pair may reuse complete, detached leaf streams from the counts in
 * this partition. No borrowed buffer or snapshot escapes the caller. */
typedef struct PgPairLeaf PgPairLeaf;
typedef struct {
    MemoryContext memory;
    PgPairLeaf *first, *last;
    Size max_allocated;
    bool complete;
} PgPairSeries;
typedef bool (*PgPairVisible)(void *ctx,ItemPointer tid);
void lp_pg_pair_capture(PgPairSeries *s,GinPostingList *segments,Size bytes,bool all_visible);
int64 lp_pg_pair_intersection(const PgPairSeries *a,const PgPairSeries *b,
                              PgPairVisible visible,void *ctx);

/* Detached entry data. A copied inline list and a posting tree root are
 * mutually exclusive. No GIN page pointer escapes the entry lock. */
typedef struct {
    BlockNumber root;
    ItemPointer items;
    int n;
    bool streamed;
    PgPairSeries *series;
} PgGinPosting;

typedef void (*PgGinMeasureLeaf)(void *ctx,uint32 key,GinPostingList *list,Size size,BlockNumber hi,PgPairSeries *series);
void lp_pg_gin_measure_trees(Relation index,PgGinPosting *entries,size_t count,
                             PgGinMeasureLeaf measure,void *ctx);

typedef struct {
    TIDBitmap *bitmap;
    PgGinPosting *postings;
    uint64 nominated;
    lp_id *trees;
    size_t ntrees;
    bool *absent;
} PgGinUnion;

typedef struct {
    lp_id *ids;
    bool *absent;
    size_t count;
    uint64 partition,binding;
} PgGinEntryBatch;
void lp_pg_gin_entry_batch(Relation index,int column,const lp_id *sorted,size_t count,
                          PgGinEntryBatch *batch);
void lp_pg_gin_entry_finish(PgGinEntryBatch *batch,bool complete);
bool lp_pg_gin_union_leaves(GinState *gin,int column,const lp_id *ids,size_t count,PgGinUnion *out);
bool lp_pg_gin_role_postings(GinState *gin,int column,const lp_id *ids,size_t count,
                             uint8 role,PgGinPosting *postings);
bool lp_pg_gin_joint_members(Relation index,int column,lp_idmap *wanted,TIDBitmap *bitmap,uint64 *nominated);
bool lp_pg_gin_union_members(Relation index,int column,const lp_id *sorted,lp_idmap *wanted,
                             TIDBitmap *bitmap,uint64 *nominated);
void lp_pg_gin_read_entries(Relation index,int column,const lp_id *ids,size_t count,int endpoint);
bool lp_pg_gin_masked_paths(Relation index, int path_col, int mask_col, Datum mask_key,
                            int endpoint, lp_idmap *wanted, lp_idmap *partners, uint8 partner_role,
                            TIDBitmap *bitmap, uint64 *nominated, bool *packed_recheck);

enum { PATH_MEMBER, PATH_FIRST, PATH_LAST };

static inline Datum lp_pg_gin_path_key(const lp_id *id, uint8 role)
{
    uint8 bytes[1+sizeof(lp_id)];
    bytes[0] = role;
    memcpy(bytes+1, id->b, sizeof(lp_id));
    return PointerGetDatum(bytes_datum(bytes, sizeof bytes));
}

static inline Datum lp_pg_gin_path_member_key(const lp_id *id)
{
    return lp_pg_gin_path_key(id,PATH_MEMBER);
}

Relation lp_pg_gin_container_index(Relation table, AttrNumber path, Oid array_type,
                                   StrategyNumber strategy, List *predicate,
                                   int *column, Oid *operation, bool *predicate_matched,
                                   Oid *cached_id, int *cached_col, bool *cached_pred);
/* Shared generation-invalidated per-partition GIN path index cache across all frontier_gin*.c probes. */
Relation lp_pg_gin_part_index(Oid parent_oid, Relation table, AttrNumber path, Oid array_type,
                              StrategyNumber strategy, List *predicate, bool assertions,
                              int part_idx, int *column, Oid *operation, bool *predicate_matched);
bool lp_pg_gin_container_matches(TupleTableSlot *slot, AttrNumber path,
                                 lp_idmap *wanted, bool all, uint64 *epoch);
void lp_pg_gin_scan_container_rows(Relation parent, const char *column,
                                   lp_idmap *wanted, StrategyNumber strategy,
                                   lp_idmap *required, bool required_any,
                                   int endpoint, lp_idmap *opposite,
                                   lp_mask256 bits, bool assertions, uint64 nom_cap,
                                   int16 min_floor, int16 max_ceil,
                                   ContainerVisit visit, void *context);
bool lp_pg_gin_read_mask_bits(ArrayType *array, lp_mask256 *mask);
static inline lp_mask256 lp_pg_gin_low_mask(lp_mask bits)
{
    return (lp_mask256){.w={bits}};
}
/* GIN can return lossy pages. Recheck the same physicality row, including
 * every high word, before accepting a path or accounting for its ordinal. */
static inline bool lp_pg_gin_mask_matches(Datum datum, const lp_mask256 *required)
{
    const lp_mask256 *stored=(const lp_mask256 *)DatumGetPointer(datum);
    for(int w=0;w<LP_MASK256_WORDS;w++)
        if((stored->w[w] & required->w[w])!=required->w[w])return false;
    return true;
}
static inline bool lp_pg_gin_mask_allowed(Datum datum, const lp_mask256 *forbidden)
{
    const lp_mask256 *stored=(const lp_mask256 *)DatumGetPointer(datum);
    for(int w=0;w<LP_MASK256_WORDS;w++)
        if((stored->w[w] & forbidden->w[w])!=0)return false;
    return true;
}
typedef struct { int ua, ub; int64 co; } SalPair;
int64 lp_pg_count_members_uncached(Oid phys_oid, const lp_id *ids,
                          int nu, int64 *df, const lp_id *variants, int nv, int64 *variant_df,
                          SalPair *pairs, int npairs);
typedef struct {
    const lp_id *vertices;
    int length, pivot;
} PgLossSpan;
void lp_pg_loss_spans(Oid phys, const PgLossSpan *spans, int n,
                      const lp_id *scope, int nscope, const lp_id *exclude, int nexclude,
                      bool claim_endpoints, PgLoss *contrast);
void lp_pg_loss_uncached(Oid phys, const lp_id *ids, int n, const int64 *df,
                         const lp_id *scope, int nscope, const lp_id *exclude, int nexclude,
                         bool claim_endpoints, PgLoss *contrast);
int64 lp_pg_member_counts(Oid phys_oid, const lp_id *ids,
                          int nu, int64 *df, const lp_id *variants, int nv, int64 *variant_df,
                          SalPair *pairs, int npairs);
void lp_pg_pre_retire_obs_hubs(Oid phys_oid, lp_idmap *wanted, int64 cap, bool bounded_claims, bool observations_only,
                               uint64 *saturated_out, uint64 *retired_out);
void lp_pg_preview_fallback(const lp_id *ids,int count,int64 cap,lp_pg_holder_visit visit,void *context);

typedef struct {
    PresenceOutput output;lp_idmap *wanted,*required,*seen;int *links;
    AttrNumber id,path,tier,mask;int floor,ceil,kinds,endpoint;bool per_part,count_only;int64 cap;lp_mask256 bits,forbid_bits;
    uint64 epoch,required_epoch,saturated,retired;Tuplestorestate *pending;MemoryContext owner;
    void (*emit_hit)(const PgHolderHit *hit,Datum mask,void *ctx);
    void *emit_ctx;
    lp_pg_holder_complete complete;
    void *complete_ctx;
    int64 *claim_counts;
    bool preview;
    int min_distinct;
    bool claims_unbounded;
    bool separate_claims;
    const lp_id *scope;
    int nscope;
    bool scope_applied,required_any;
} HolderRead;
void lp_pg_gin_run_holders_query(HolderRead *read,const lp_id *ids,int count,const lp_id *required,int nrequired);
