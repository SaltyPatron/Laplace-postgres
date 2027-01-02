/* Shared fmgr adapters; Native owns identity, geometry and text. */
#ifndef LAPLACE_PG_CORE_H
#define LAPLACE_PG_CORE_H
#include "postgres.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "utils/array.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "executor/tuptable.h"
#include "access/tupconvert.h"
#include "lib/stringinfo.h"
#include "laplace/laplace.h"
#include "laplace/tier0.h"
#include "laplace/highway.h"
#include "laplace/perfcache.h"
#include "laplace/geometry.h"
#include "laplace/consensus.h"
#include "laplace/json.h"
#include "varatt.h"

const lp_tier0_record *lp_pg_tier0(void);
lp_text *lp_pg_text_context(void);
const lp_layout *lp_pg_flags(void);
const lp_highway *lp_pg_highway(void);
typedef struct PgRoutes PgRoutes;
PgRoutes *lp_pg_routes(void);
PgRoutes *lp_pg_routes_optional(void);
void lp_pg_routes_free(PgRoutes *routes);
void lp_pg_routes_resolve(PgRoutes *routes);
void lp_pg_routes_queue_predicate(PgRoutes *routes,const lp_id *rel);
int lp_pg_route_refusals(const PgRoutes *routes,lp_id **ids);
bool lp_pg_route_lateral(const PgRoutes *routes,const lp_id *id);
bool lp_pg_layout_id(const lp_tier0_record *t0,const lp_layout *flags,const lp_id *id);
bool lp_pg_internal_head(const PgRoutes *routes,const lp_id *id);
bool lp_pg_local_step(PgRoutes *routes, const lp_claim_parts *claim,
                      lp_mask mask, lp_path path, bool outbound);
bool lp_pg_path_is_packaging(lp_path path);
bool lp_pg_is_structural_claim(PgRoutes *routes, const lp_highway *hw,
                               const lp_claim_parts *claim, lp_mask mask, lp_path path);
int32 lp_pg_rivalry_slot_mode(const PgRoutes *routes, const lp_highway *hw,
                              const lp_claim_parts *claim);
bool lp_pg_rivalry_slot_classify(const PgRoutes *routes, const lp_highway *hw,
                                 const lp_claim_parts *claim,
                                 int32 *mode_out, uint8 *key_out, uint32 *side_out,
                                 lp_id *probe_id_out, int16 *probe_endpoint_out);
double lp_pg_route_weight(const PgRoutes *routes, const lp_id *rel);
double lp_pg_claim_priority_weight(const PgRoutes *routes, const lp_highway *hw,
                                   const lp_claim_parts *claim);
void lp_pg_classify_claim_targets(const lp_highway *hw, const lp_id *ids, size_t count,
                                  lp_idmap *packaging_out, lp_idmap *feat_tuple_out);

typedef struct {
    uint64 gin_scans;
    uint64 postings_nominated;
    uint64 heap_visited;
    uint64 exact_pages;
    uint64 lossy_pages;
} PgScanCounters;
void lp_pg_record_scan_counters(uint64 gin_scans, uint64 nominated, uint64 visited,
                                uint64 exact_pages, uint64 lossy_pages);
PgScanCounters lp_pg_get_scan_counters(bool reset);
/* The chess perf-cache laplace.chess names; required: an error rather than NULL when none is configured or there. */
const lp_perfcache *lp_pg_chess(bool required);
/* Typed mask accessors: entity.mask is pass-by-value bigint (64-bit),
 * physicality.mask is pass-by-reference mask256 (32-byte plain). */
static inline lp_mask lp_pg_entity_mask(Datum mask){ return (lp_mask)DatumGetInt64(mask); }
static inline Datum lp_pg_entity_mask_sql(lp_mask value){ return Int64GetDatum((int64)value); }
/* One encoding for GIN index entries and frontier query keys. */
static inline int lp_pg_mask256_keys(const lp_mask256 *mask, Datum *keys)
{
    int count=0;
    for(int w=0;w<LP_MASK256_WORDS;w++){
        uint64 bits=mask->w[w];
        while(bits){
            keys[count++]=Int16GetDatum((int16)(w*LP_MASK_BITS+__builtin_ctzll(bits)));
            bits&=bits-1;
        }
    }
    return count;
}
static inline lp_mask256 lp_pg_phys_mask256(Datum mask){ return *(const lp_mask256 *)DatumGetPointer(mask); }
static inline lp_mask lp_pg_phys_mask_w0(Datum mask){
    const lp_mask256 *m = (const lp_mask256 *)DatumGetPointer(mask);
    return m ? m->w[0] : 0;
}
static inline Datum lp_pg_phys_mask256_datum(const lp_mask256 *value){
    lp_mask256 *m = (lp_mask256 *)palloc(sizeof(lp_mask256));
    memcpy(m, value, sizeof(lp_mask256));
    return PointerGetDatum(m);
}
/* The four frozen Native row roles occupy the low bits of physicality.mask. */
StaticAssertDecl(LP_KIND_CLAIM == 0 && LP_KIND_RECORD == 1 && LP_KIND_TUPLE == 2 && LP_KIND_FILE == 3,
                 "reconcile the SQL role predicates when changing Native row roles");
static inline lp_mask lp_pg_kind_mask(unsigned slot){ return UINT64_C(1) << slot; }
bytea *lp_pg_path_export(Datum geometry);
bytea *lp_pg_path_ewkb(Datum geometry);
Datum lp_pg_geom_from_ewkb(const uint8 *ewkb, size_t len, int32 srid);
Datum lp_pg_path_enrich_datum(Datum recorded, Datum incoming);
bytea *lp_pg_merge_path_ewkb(const bytea *recorded, const bytea *incoming);
lp_id *lp_pg_path_keys(bytea *ewkb, int *n);
lp_id *lp_pg_ordered_parts(Datum path, int *count);

typedef struct { lp_id first, last; bool found; } lp_pg_path_ends;
bool lp_pg_path_end_span(void *context, const lp_ewkb_span *span);
lp_pg_path_ends lp_pg_path_endpoints(bytea *ewkb);

/* Bind the installed extension, never the caller's search_path. PostgreSQL
 * catalog invalidation refreshes names after schema/extension changes. */
int64 lp_pg_posting_population(void);
int64 lp_pg_publication_epoch(void);
void lp_pg_posting_delta(int64 delta);
void lp_pg_read_changed(void);
bool lp_pg_read_generation_id(lp_id *out);
Oid lp_pg_schema(void);
Oid lp_pg_relation(const char *name);
uint64 lp_pg_binding_generation(void);
char *lp_pg_sql(const char *sql);

/* Complete ID-addressed path frontier. Native range routing and primary
 * indexes retain ascending ID order without sorting geometry in SQL. */
typedef void (*lp_pg_path_visit)(const lp_id *id,Datum path,Datum mask,void *context);
void lp_pg_lookup_paths(const lp_id *ids,size_t count,bool masks,lp_pg_path_visit visit,void *context);
void lp_pg_lookup_paths_until(const lp_id *ids,size_t count,bool masks,lp_pg_path_visit visit,void *context,const bool *done,lp_idmap *tiers);
void lp_pg_read_path_masks(const lp_id *ids,const int16 *tiers,size_t n,lp_mask256 *masks,bool *found);
void lp_pg_lookup_paths_tiers(const lp_id *ids,size_t count,bool masks,int16 min_tier,int16 max_tier,lp_pg_path_visit visit,void *context);
/* Packed [text,language] and [lemma,language,concept] only. The output
 * maps the tuple ID to lp_claim_parts, with language checked in the ROM. */
void lp_pg_language_tuples(const lp_id *ids,size_t count,lp_idmap *out);
/* Witness metadata uses the same snapshot/ACL/primary-index owner. A missing
 * lineage is NULL; missing witness IDs produce no callback. */
typedef void (*lp_pg_witness_visit)(const lp_id *id,const lp_id *lineage,double trust,void *context);
void lp_pg_lookup_witnesses(const lp_id *ids,size_t count,bool lineage,lp_pg_witness_visit visit,void *context);
void lp_pg_scan_all_witnesses(lp_pg_witness_visit visit,void *context);
typedef void (*lp_pg_testimony_batch)(Oid partition, ItemPointerData *tids, size_t count);
void lp_pg_testimony_claims(const lp_id *witnesses,size_t count,lp_idmap *claims,
                            lp_pg_testimony_batch visit);
Relation lp_pg_testimony_index(Relation table,AttrNumber witness,AttrNumber games);
void lp_pg_count_testimony(lp_idmap *by_witness);
int64 lp_pg_testimony_total(const lp_id *witness);
typedef struct {
    Oid table, index;
    size_t ordinal;
    lp_id predicate;
    int tier;
} PgPredicateRun;
typedef bool (*lp_pg_predicate_visit)(const PgPredicateRun *run, const lp_id *claim, void *context);
bool lp_pg_predicate_contains(const PgPredicateRun *run, const lp_id *claim);
bool lp_pg_scan_predicates(const lp_idmap *predicates, int tier_filter,
                           lp_pg_predicate_visit visit, void *context);
/* Complete direct-container frontier through canonical GIN indexes, with
 * PostgreSQL bitmap visibility/lossy rechecks and ascending parent-ID visits. */
void lp_pg_lookup_containers(const lp_id *ids,size_t count,bool masks,bool assertions,lp_pg_path_visit visit,void *context);
/* Scan all canonical physicality partitions whose mask carries every bit in `bits`
 * via the composite GIN mask index (zero SPI, bitmap heap order, flat per-tuple memory). */
void lp_pg_scan_claims_by_mask(lp_mask256 required, lp_pg_path_visit visit, void *context);
/* Assertion frontiers select actual CLAIM/RECORD vertices before acquiring
 * ordinary content parents. The path remains the authority for every edge. */
bool lp_pg_path_has_roles(Datum path,uint8 roles);
/* Registered witness roots, or an explicit subset; visit each stored path once. */
typedef void (*lp_pg_stored_path_visit)(const lp_id *id,lp_path path,Datum mask,void *context);
void lp_pg_walk_witnesses(ArrayType *roots,lp_pg_stored_path_visit visit,void *context);
/* Positive classifications (for example mapped Tier-0 IDs) are retained.
 * Only false entries are probed; missing stored IDs stay false. */
void lp_pg_present(const lp_id *ids,size_t count,bool *present);
void lp_pg_present_tiers(const lp_id *ids,const int16 *tiers,size_t count,bool *present);
void lp_pg_present_physicality(const lp_id *ids,const int16 *tiers,size_t count,bool *present);

typedef struct { Oid partition; lp_id id; int64 ordinal; } PresenceKey;
typedef struct { Oid partition; ItemPointerData tuple; } CarrierLocation;
typedef struct { FunctionCallInfo fcinfo; Tuplestorestate *output; TupleDesc descriptor; } PresenceOutput;
typedef void (*NativeKeyVisit)(TupleTableSlot *slot,const PresenceKey *key,void *context);
Oid lp_pg_enrichment_partition(Oid target, struct PartitionKeyData *key, struct PartitionDescData *partitions, Datum value);
void lp_pg_indexed_keys(Relation parent,const char *column,PresenceKey *keys,size_t count,NativeKeyVisit visit,void *context);
/* For standing reductions keyed by input ordinal, independent of visit order. */
void lp_pg_standing_keys(Relation parent,const char *column,PresenceKey *keys,size_t count,NativeKeyVisit visit,void *context);
void lp_pg_indexed_keys_tiers(Relation parent,const char *column,PresenceKey *keys,size_t count,int16 min_tier,int16 max_tier,NativeKeyVisit visit,void *context);
void lp_pg_acquired_rows(Relation parent,PresenceKey *keys,size_t count,lp_idmap *carriers,NativeKeyVisit visit,void *context,const bool *done);
Relation lp_pg_read_parent(Oid target,const char **column,const char *const *selected,int columns);
Relation lp_pg_presence_parent(Oid target,const char **column,int columns);
void lp_pg_presence_keys(FunctionCallInfo fcinfo,Tuplestorestate *output,TupleDesc descriptor,Relation parent,const char *column,PresenceKey *keys,int count);

typedef struct { lp_id claim, trunk; double games, tokens, score; uint32_t position; double trust; int witness, share_bp;
                 lp_id dependence; double source_trust, fisher; uint8_t has_dependence, trust_missing; } PgAttrRow;
typedef lp_vec(PgAttrRow) PgAttrRows;
typedef struct {
    double trust;                 /* first member: shared provenance lookup */
    lp_id lineage, root;
    uint8_t has_lineage, state;
} PgSeriesWitness;
typedef struct { lp_mask claim; MemoryContext context; } PgClaimBinding;
typedef struct { PgClaimBinding binding; lp_idmap *front; void *dag; size_t found; } PgClaimFrontier;

void lp_pg_claim_bind(PgClaimBinding *binding);
void lp_pg_claim_frontier_row(const lp_id *id, Datum path, Datum mask, void *context);
void lp_pg_witness_metadata(const lp_id *id, const lp_id *lineage, double trust, void *context);
void lp_pg_rollup_sources(PgAttrRows *rows);
typedef void (*lp_pg_context_visit)(const lp_id *claim, const lp_id *record, void *context);
void lp_pg_positive_contexts(const lp_id *claims, int n, lp_idmap *sources,
                             lp_pg_context_visit visit, void *context);
void lp_pg_compute_attested_registry(const lp_id *claims, int n, Oid idarr, int witnessed_only,
                                     int include_files, const lp_idmap *roots,
                                     const lp_idmap *known_witnesses, PgAttrRows *out, lp_idmap **registry,
                                     void (*testimony)(const void *,const void *,const uint64_t *,size_t,double,void *), void *testimony_context);
void lp_pg_compute_attested_rows(const lp_id *claims, int n, Oid idarr, int witnessed_only,
                                 int include_files, const lp_idmap *roots, const lp_idmap *known_witnesses, PgAttrRows *out);
typedef struct {
    lp_id trunk, claim, dependence_root;
    double games, tokens, score, dependence_trust;
    int32 position;
    bool has_dependence;
} PgContainedSeriesRow;
typedef lp_vec(PgContainedSeriesRow) PgContainedSeriesRows;
void lp_pg_contained_series(const lp_id *roots, int nroots, PgContainedSeriesRows *out);
void lp_pg_read_attestation_rows(const lp_id *claims, int n, const lp_idmap *roots, PgAttrRows *out, lp_idmap *witnesses);
void lp_pg_read_attestation_stage(Oid selection_relid, PgAttrRows *out, lp_idmap *witnesses);
void lp_pg_read_claim_evidence(const lp_id *claims, int n, Oid idarr, int include_files,
                               const lp_idmap *scope, PgAttrRows *rows, lp_idmap *registry);

/* The live parameter buffers and the actual PostgreSQL array boundary size
 * every indexed frontier transfer. This is a window, never an input limit. */
static inline size_t frontier_window_ids(void)
{
    uint64 bytes = (uint64)work_mem * 1024;
    size_t overhead = ARR_OVERHEAD_NONULLS(1);
    size_t per_id = Max(sizeof(Datum) + sizeof(lp_id), 2 * sizeof(lp_id));
    size_t array_ids = (MaxAllocSize - overhead) / sizeof(lp_id);
    size_t budget_ids = bytes > overhead ? (size_t)((bytes - overhead) / per_id) : 0;
    return Max((size_t)1, Min(budget_ids, array_ids));
}
/* The generic overlap operator can stream large membership ranges. Sparse
 * stored-ID frontiers need exact entry seeks instead: their random BLAKE3
 * bounds otherwise cover almost the whole GIN dictionary. Native callers select
 * the access strategy explicitly, without limiting the input identities. */
#define LP_PG_GIN_RANGE_IDS (BLCKSZ / sizeof(lp_id))
/* Native ScanKeys can request exact postings without exposing a second SQL
 * operator. The support routines recognize this access strategy; its predicate
 * and lossy recheck are the ordinary overlap operation. */
#define LP_PG_GIN_EXACT_OVERLAPS 10
#define LP_PG_GIN_FIRST_ANY 11
#define LP_PG_GIN_LAST_ANY 12
#define LP_PG_GIN_BOTH_ANY 13
#define LP_PG_GIN_JOINT 14

static inline Datum id_datum(const lp_id *id){ uint8 *u = palloc(16); memcpy(u, id->b, 16); return PointerGetDatum(u); }

static inline ArrayType *id_array_of(Oid el, const lp_id *ids, int n){
    Datum *d = palloc(sizeof(Datum) * (n ? n : 1));
    /* construct_array copies each fixed-width ID before returning. Borrow the
     * caller's immutable input instead of allocating and freeing every ID. */
    for (int i = 0; i < n; i++) d[i] = PointerGetDatum(ids + i);
    ArrayType *array = construct_array(d, n, el, 16, false, TYPALIGN_CHAR);
    pfree(d);
    return array;
}

static inline ArrayType *id_array(FunctionCallInfo fcinfo, const lp_id *ids, int n){
    Oid el = get_element_type(get_fn_expr_rettype(fcinfo->flinfo));
    if (!OidIsValid(el)) ereport(ERROR, (errmsg("laplace: the function does not return an array of IDs")));
    return id_array_of(el, ids, n);
}
static inline bytea *bytes_datum(const uint8 *b, size_t n){
    bytea *r = palloc(VARHDRSZ + n); SET_VARSIZE(r, VARHDRSZ + n); memcpy(VARDATA(r), b, n); return r;
}
static inline bytea *coord_ewkb(const lp_coord *c){
    uint8 e[37]; lp_ewkb_coord(c, e, sizeof e); return bytes_datum(e, sizeof e);
}
static inline lp_ref trunk_of(text *t, lp_ref *parts, size_t cap, size_t *np){
    lp_ref one; size_t n;
    return lp_text_parts(lp_pg_text_context(), (const uint8_t *)VARDATA_ANY(t), VARSIZE_ANY_EXHDR(t), parts ? parts : &one, parts ? cap : 1, np ? np : &n);
}

static inline lp_id *ids_of(ArrayType *a, int *n){
    Datum *d; bool *nulls; deconstruct_array(a, ARR_ELEMTYPE(a), 16, false, TYPALIGN_CHAR, &d, &nulls, n);
    lp_id *ids = palloc(sizeof(lp_id) * (*n ? *n : 1));
    for (int i = 0; i < *n; i++) {
        if (nulls[i]) ereport(ERROR, (errmsg("laplace: IDs cannot be null")));
        memcpy(ids[i].b, DatumGetPointer(d[i]), 16);
    }
    if (d) pfree(d);
    if (nulls) pfree(nulls);
    return ids;
}

static inline Tuplestorestate *set_begin(FunctionCallInfo fcinfo, const char *name, TupleDesc *td){
    ReturnSetInfo *rsi = (ReturnSetInfo *)fcinfo->resultinfo;
    if (!rsi || !IsA(rsi, ReturnSetInfo) || !(rsi->allowedModes & SFRM_Materialize)) ereport(ERROR, (errmsg("%s: set-valued function called in a context that cannot accept a set", name)));
    if (get_call_result_type(fcinfo, NULL, td) != TYPEFUNC_COMPOSITE) ereport(ERROR, (errmsg("%s: composite result expected", name)));
    MemoryContext old = MemoryContextSwitchTo(rsi->econtext->ecxt_per_query_memory);
    Tuplestorestate *ts = tuplestore_begin_heap(true, false, work_mem); *td = CreateTupleDescCopy(*td); MemoryContextSwitchTo(old);
    rsi->returnMode = SFRM_Materialize; rsi->setResult = ts; rsi->setDesc = *td;
    return ts;
}

static inline void set_put(FunctionCallInfo fcinfo, Tuplestorestate *ts, TupleDesc td, Datum *v, bool *nl){
    MemoryContext m = MemoryContextSwitchTo(((ReturnSetInfo *)fcinfo->resultinfo)->econtext->ecxt_per_query_memory);
    tuplestore_putvalues(ts, td, v, nl); MemoryContextSwitchTo(m);
}

static inline TupleConversionMap *lp_pg_tuple_conversion(TupleDesc child, TupleDesc parent){
    if (child->natts == parent->natts) {
        bool same = true;
        for (int i = 0; i < parent->natts; i++) {
            Form_pg_attribute ca = TupleDescAttr(child, i), pa = TupleDescAttr(parent, i);
            if (ca->attisdropped != pa->attisdropped ||
                (!pa->attisdropped && (ca->atttypid != pa->atttypid || strcmp(NameStr(ca->attname), NameStr(pa->attname)) != 0))) {
                same = false; break;
            }
        }
        if (same) return NULL;
    }
    return convert_tuples_by_name(child, parent);
}

/* Direct-AM canonical partition/index cache & batch access primitives (zero SPI). */
int lp_pg_canonical_partitions(const char *relname, const Oid **parts, const Oid **pks, const Oid **aux, const Oid **aux2);
int lp_pg_canonical_tier_bounds(const char *relname, const int16 **min_tiers, const int16 **max_tiers);
typedef void (*lp_pg_entity_coord_visit)(int64 ordinal, const lp_id *id, int16 tier, Datum coord, int64 hilbert, void *context);
void lp_pg_lookup_entity_coords(const lp_id *ids, size_t count, lp_pg_entity_coord_visit visit, void *context);
void lp_pg_lookup_entity_coords_ex(const lp_id *ids, size_t count, bool want_tier, lp_pg_entity_coord_visit visit, void *context);
/* Supply a PgCoord4 map keyed by the distinct entity IDs. Atoms come from
 * the ID-sorted ROM. All other IDs are resolved in one indexed read. */
typedef struct { double x[4]; bool has; } PgCoord4;
void lp_pg_coords_load(lp_idmap *at);
const lp_tier0_record *lp_pg_atom_point(const lp_tier0_record *floor, const lp_id *id, double point[4]);
size_t lp_pg_curve_points(lp_idmap *coords, const lp_id *ids, size_t count, double *points);
void lp_pg_lookup_entity_tiers(const lp_id *ids, size_t count, int16 *tiers);
void lp_pg_attestation_proofs(const lp_id *claims, int n, const lp_idmap *roots,
                              const lp_idmap *registered, bool *allowed);
void lp_pg_read_attestation_pk(const lp_id *claims, int n, const lp_idmap *roots, PgAttrRows *out, lp_idmap *witnesses);
void lp_pg_read_attestation_pk_present(const lp_id *claims, int n, const lp_idmap *roots, PgAttrRows *out, lp_idmap *witnesses, lp_idmap *published);

typedef struct { lp_id id; int16 tier; Datum coord; double distance; } PgKnnHit;
int lp_pg_knn4d_scoped_masked(const double query[4], int k, int16 min_tier, bool has_max_tier, int16 max_tier,
                              bool has_mask_filter, const lp_mask256 *req_mask, const lp_mask256 *forbid_mask,
                              const lp_id *exclude_id, const lp_id *witnesses, int nwitnesses, PgKnnHit *out);
int lp_pg_knn4d_scoped(const double query[4], int k, int16 min_tier, bool has_max_tier, int16 max_tier,
                       const lp_id *exclude_id, const lp_id *witnesses, int nwitnesses, PgKnnHit *out);
int lp_pg_knn4d(const double query[4], int k, bool angular, int16 min_tier, bool has_max_tier, int16 max_tier, const lp_id *exclude_id, PgKnnHit *out, MemoryContext result_ctx);

typedef struct { int64 ordinal; lp_id entity; Datum path; int16 tier; int16 kind; bool hub; lp_mask256 form; } PgHolderHit;
typedef void (*lp_pg_holder_visit)(const PgHolderHit *hit, void *context);
typedef bool (*lp_pg_holder_complete)(int64 ordinal, void *context);
void lp_pg_holders_until(const lp_id *ids,int count,lp_pg_holder_visit visit,
                         lp_pg_holder_complete complete,void *context);
void lp_pg_preview_holders(const lp_id *ids,int count,int64 cap,lp_pg_holder_visit visit,void *context);
void lp_pg_claim_holder_counts(const lp_id *ids, int count, int64 *claims);
void lp_pg_joint_observations(const lp_id *ids, int count, int16 floor,
                              lp_pg_holder_visit visit, void *context);
void lp_pg_holders_direct(const lp_id *ids, int count, const lp_id *required, int nrequired,
                          bool per_part, int16 floor, int64 cap, int16 kinds,
                          lp_mask bits, int16 endpoint, lp_pg_holder_visit visit, void *context);
void lp_pg_holders_bounded_direct(const lp_id *ids, int count, const lp_id *required, int nrequired,
                                  bool per_part, int16 floor, int16 ceil, int64 cap, int16 kinds,
                                  lp_mask bits, int16 endpoint, lp_pg_holder_visit visit, void *context);
void lp_pg_holders_masked_direct(const lp_id *ids, int count, const lp_id *required, int nrequired,
                                 bool per_part, int16 floor, int16 ceil, int64 cap, int16 kinds,
                                 const lp_mask256 *req_mask, const lp_mask256 *forbid_mask,
                                 int16 endpoint, lp_pg_holder_visit visit, void *context);
void lp_pg_mark_holders_exist(const lp_id *ids, const int16 *tiers, size_t count,
                              bool *has_holder, bool *needs_fallback);

typedef struct {
    int64 i; lp_id entity; Datum path;
    double rating, deviation, volatility; int64 matches;
    lp_mask mask;
    lp_mask256 form;
} PgClaimHit;
#define LP_QUERY_CONFIDENCE_K 2.0
typedef void (*lp_pg_claim_visit)(const PgClaimHit *hit, void *context);
typedef struct {
    const lp_id *middle, *refuse, *witnesses;
    int nmiddle, nrefuse, nwitnesses;
    bool scoped, directed;
    /* COUPLE accepts any tuple with two distinct ends. PULL uses triples. */
    bool strand;
    bool distinct_peers;
    bool has_req_mask, has_forbid_mask;
    lp_mask256 req_mask, forbid_mask;
    bool has_min_tier, has_max_tier;
    int16 min_tier, max_tier;
    PgRoutes *emit_routes;
    const lp_id *exclude_target;
    /* A settled graph walk can exclude destinations already reached more
     * cheaply. Ordinary ranked reads have no search state. */
    const lp_frontier *frontier;
    Oid idarr;
    double k, per_hop;
} PgEdgeQuery;
void lp_pg_ranked_edges(const lp_id *ids, int count, int64 prefix, const PgEdgeQuery *q,
                        lp_pg_claim_visit visit, void *ctx);
/* Unordered, complete claim stream for a consumer with its own ranking. */
void lp_pg_claim_windows(const lp_id *ids,int count,int16 endpoint,
                         const lp_id *middle,int nmiddle,int64 arity,
                         lp_pg_claim_visit visit,void *ctx);
void lp_pg_claims_each_direct(const lp_id *ids, int count, int64 fan, lp_mask bits,
                              const lp_id *refuse, int nrefuse, int16 endpoint,
                              const lp_id *include, int ninclude, int64 arity,
                              const lp_id *opposite, int nopposite,
                              lp_pg_claim_visit visit, void *context);
void lp_pg_claims_each_bounded_direct(const lp_id *ids, int count, int64 fan, lp_mask bits,
                                      const lp_id *refuse, int nrefuse, int16 endpoint,
                                      const lp_id *include, int ninclude, int64 arity,
                                      const lp_id *opposite, int nopposite,
                                      int16 min_tier, int16 max_tier,
                                      lp_pg_claim_visit visit, void *context);
void lp_pg_claims_each_scoped_direct(const lp_id *ids, int count, int64 fan, lp_mask bits,
                                     const lp_id *refuse, int nrefuse, int16 endpoint,
                                     const lp_id *include, int ninclude, int64 arity,
                                     const lp_id *opposite, int nopposite,
                                     bool has_scope, const lp_id *witnesses, int nwitnesses, Oid idarr,
                                     lp_pg_claim_visit visit, void *context);
void lp_pg_solve_scoped_standings(const lp_id *claims, int n, Oid idarr,
                                  const lp_id *witnesses, int nwitnesses, lp_idmap *out);
/* A proof batch belongs to one operator invocation and one scope. */
typedef struct PgWitnessBatch PgWitnessBatch;
PgWitnessBatch *lp_pg_witness_batch(MemoryContext owner,const lp_id *scope,int nscope);
void lp_pg_filter_witness_batch(PgWitnessBatch *batch,const lp_id *entities,
                                size_t count,bool *allowed,bool more);
void lp_pg_witness_batch_end(PgWitnessBatch *batch);
void lp_pg_filter_witness_entities(const lp_id *entities, size_t count,
                                   const lp_id *witnesses, int nwitnesses, bool *allowed);
void lp_pg_filter_witness_ancestors(const lp_id *entities, size_t count,
                                    const lp_id *witnesses, int nwitnesses, bool *allowed);
void lp_pg_truncate_rel(Oid rel1, Oid rel2);

typedef struct PgSalience {
    int16 tier;
    int64 df;
    int64 total;
    double info_bits;
    double span_lift;
    double loss_contrast;
    double salience;
    bool layout;
    bool loss_present;
} PgSalience;

void lp_pg_salience(const lp_id *occ, int nocc, const lp_id *scope, int nscope, PgSalience *out);
void lp_pg_posting_counts(const lp_id *ids, int count, PgSalience *out);
void lp_pg_salience_df(const lp_id *ids, int count, PgSalience *out);
void lp_pg_peer_salience(const lp_idmap *peers, PgSalience *out);
typedef struct { int64 paths; uint64 last_seen; } PgPeerCount;
typedef struct {
    lp_id target;
    int16 ceiling;
    uint32 radius;
    uint32 budget;
    uint64 paths, clipped, candidates;
} PgPeerScope;
bool lp_pg_peer_counts_read(PgPeerScope *scope,lp_idmap *counts);
void lp_pg_peer_counts_store(const PgPeerScope *scope,lp_idmap *counts);

typedef struct {
    char *text;
    int len;
    bool is_hex;
} PgLabelEntry;
void lp_pg_realize_labels_map(const lp_id *ids, size_t count, int32 max_text,
                              bool exact_text, MemoryContext ctx, lp_idmap *out_map);
void lp_pg_realize_text_map(const lp_id *ids, size_t count, int32 max_text,
                            MemoryContext ctx, lp_idmap *out_map);
void lp_pg_preview_labels_map(const lp_id *ids, size_t count, int32 max_chars,
                              MemoryContext ctx, lp_idmap *out_map);

typedef struct {
    int16 tier;
    int64 mask;
    bool present;
    int64 hilbert;
} PgEntityMeta;
void lp_pg_lookup_entity_form(const lp_id *ids, size_t count, lp_idmap *out_map, bool need_tier, bool need_hilbert);
void lp_pg_lookup_entity_meta(const lp_id *ids, size_t count, lp_idmap *out_map);
void lp_pg_lookup_entity_masks(const lp_id *ids, size_t count, lp_idmap *out_map);
bool lp_pg_gin_has_mask(Relation table, Relation index, AttrNumber column, int bits);

typedef struct {
    double rating;
    double deviation;
    double volatility;
    int64 matches;
    bool present;
} PgStandingEntry;
void lp_pg_lookup_standings(const lp_id *ids, size_t count, lp_idmap *out_map);

typedef struct {
    lp_id file;
    uint64 keys;
    uint64 hubs;
    int32 levels;
    bool cut;
    lp_id unit;
    lp_id excerpt;  /* first matching expression within the shared unit */
    int64 unit_length;
    int64 total_hits;
    const uint64 *counts;
    size_t ncounts;
    int16 unit_tier;
} PgHeldFileHit;
typedef void (*lp_pg_held_file_visit)(const PgHeldFileHit *hit, void *context);
void lp_pg_held_files_direct(const lp_id *ids, int count, const lp_id *trunk, int ntrunks,
                             int64 cap, int64 most, bool search_original,
                             uint64 *out_hubs, int32 *out_levels, bool *out_cut,
                             lp_pg_held_file_visit visit, void *context);

bool lp_pg_resolve_ref_id(text *input, lp_id *out);

/* Band zero is the unfiltered standing, leaving one bit per named band. */
enum { PG_BAND_CAP = sizeof(uint32)*CHAR_BIT - 1 };
typedef struct {
    int32 band;
    const char *name;
    const lp_id *preds;
    int npreds;
} PgGovernedBandDef;
void lp_pg_reader_predicates(const char *key,lp_idmap *into);
lp_id lp_pg_locale_predicate(void);
const PgGovernedBandDef *lp_pg_governed_bands(int *out_count);
bool lp_pg_is_cili_code(const char *s, int len);
void lp_pg_resolve_ili_labels_default(const lp_id *ili_ids, size_t n_ili,
                                      lp_idmap *part_text_map,
                                      const char *lang_code, int lang_len,
                                      int32 max_text, MemoryContext ctx,
                                      lp_idmap *out_ili_labels);

typedef struct {
    const char *category;
    const char *highway_list;
    const char *highway_say;
    char *banks_json;
} PgEntityClass;
void lp_pg_classify_entity(const lp_id *id, lp_mask emask, const lp_mask256 *pform,
                           MemoryContext ctx, PgEntityClass *out);

typedef struct {
    lp_id witness;
    lp_id record_id;
    double trust;
    char *name;
    int name_len;
} PgWitnessNameEntry;
/* Register by ID before ranking. Resolve only the chosen source labels. */
void lp_pg_witness_entries(const lp_idmap *wanted, lp_idmap *by_witness, lp_idmap *by_record);
void lp_pg_witness_labels(MemoryContext ctx, const lp_idmap *wanted, lp_idmap *by_witness);
typedef struct {
    lp_id witness;
    double trust;
    size_t distance;
    bool found;
} PgSourcePick;
void lp_pg_container_sources(const lp_id *ids, size_t count, PgSourcePick *picks,
                             lp_idmap *by_witness);

typedef struct {
    lp_id id;
    int32 best_span;
    int64 total_times;
    int64 total_paths;
    uint64 last_path;
} PgCompAcc;
typedef lp_vec(lp_id) PgSegments;
bool lp_pg_continuation_label(const PgLabelEntry *entry);
void lp_pg_continuation_text(text *prompt, PgSegments *parts);
void lp_pg_continuation_topic(const lp_id *topic, PgSegments *parts);
void lp_pg_collect_continuations(const lp_id *ids, int n, lp_idmap *acc);

/* Shared extension helpers replacing per-file wheels (JSON escaper, bytea[] unpacker, distinct witness counts). */
void lp_pg_append_json_escaped(StringInfo out, const char *s, int len);
typedef struct {
    text *pathname, *filename, *syntax;
    lp_id original, pathname_id, filename_id, syntax_id;
    bool is_file, has_original, has_pathname, has_filename, has_syntax;
} PgFileMetadata;
void lp_pg_file_originals(const lp_id *ids, int n, PgFileMetadata *out);
/* Results are indexed by input occurrence, in the caller's memory context. */
void lp_pg_file_metadata(const lp_id *ids, int n, PgFileMetadata *out);

lp_id *lp_pg_parse_bytea_ids(ArrayType *arr, int *out_n, const char *fn_name, bool allow_empty, bool skip_nulls);
typedef struct { lp_id claim, trunk; } PgWitnessLink;
typedef lp_vec(PgWitnessLink) PgWitnessLinks;
/* Counts are int64, unique by claim/witness across lineage rows. */
void lp_pg_claim_witness_counts(const lp_idmap *claims, lp_idmap *counts, PgWitnessLinks *links);
void lp_pg_claim_lineage_counts(const lp_idmap *claims, int64 *lineages);
#endif
