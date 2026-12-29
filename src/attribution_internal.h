/* Shared types and cross-TU helpers for attribution, series solving, witness
 * registration/measurement, orphan/forget sweeps, and stage publication. */
#ifndef LAPLACE_PG_ATTRIBUTION_INTERNAL_H
#define LAPLACE_PG_ATTRIBUTION_INTERNAL_H

#include "pg_core.h"
#include "geo.h"
#include "access/genam.h"
#include "access/heapam.h"
#include "access/htup_details.h"
#include "access/skey.h"
#include "access/stratnum.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/xact.h"
#include "catalog/index.h"
#include "catalog/namespace.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_class.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_type_d.h"
#include "executor/executor.h"
#include "nodes/makefuncs.h"
#include "optimizer/optimizer.h"
#include "partitioning/partdesc.h"
#include "rewrite/rewriteHandler.h"
#include "storage/lmgr.h"
#include "utils/acl.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"
#include "utils/lsyscache.h"
#include "utils/partcache.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "laplace/consensus.h"
#include <math.h>
#include <limits.h>

typedef struct { lp_id claim, witness, lineage; uint64_t games; double score, trust; uint8_t has_lineage; } PgSeriesObservation;
typedef struct {
    lp_idmap *claims, *witnesses, *queried;
    lp_strmap *pending, *pairs, *trusts;
    lp_vec(PgSeriesObservation) observations;
    lp_vec(lp_series_entry) entries;
    lp_vec(size_t) ancestry;
    lp_vec(lp_id) frontier;
    PgAttrRows historical;
} PgSeriesBatch;

#define PG_WRITER_BATCH 512

typedef struct {
    Relation rel;
    TupleDesc td;
    EState *estate;
    ResultRelInfo *rri;
    TupleTableSlot *old_slot;
    TupleTableSlot *new_slot;
    TupleTableSlot **batch_slots;
    int batch_n;
    BulkInsertState bistate;
    bool did_bulk;
    bool changed;
    ExprState **def_states;
    CommandId cid;
    Snapshot snap;
} PgRelWriter;

typedef struct {
    lp_id *claims;
    lp_standing *standings;
    bool *present;
    size_t count;
} PgEvaluatedSeries;

typedef struct {
    lp_id claim;
    lp_standing standing;
    bool present;
    Oid partition;
    size_t orig_idx;
} ConsensusWriteItem;

typedef struct {
    lp_id claim, witness, lineage;
    int64 games, tokens;
    double score, trust, wins;
    int32 pos;
    bool has_lin, has_pos, has_trust, has_wins;
    uint8 claim_tier;
    Oid partition;
    ItemPointerData tid;
    bool found, unchanged;
} MeasureAttestItem;
typedef lp_vec(MeasureAttestItem) MeasureAttestItemVec;

typedef struct {
    const MeasureAttestItem *item;
    AttrNumber ac, aw, al, ag, atok, ascore, apos, atrust;
    bool preserve_identity;
} MeasureFillCtx;

typedef struct {
    lp_id id, lineage;
    double trust;
    bool has_lin;
    Oid partition;
    ItemPointerData tid;
    bool found, unchanged;
} WitnessRegItem;

/* Shared helpers defined in attribution.c */
void lp_pg_attr_series_batch_free(void *arg);
Oid lp_pg_attr_series_stage(Oid id, const char *column, Oid native_id, bool local_selection);
void lp_pg_attr_require_stage_kind_lock(Oid id, bool allow_temp, bool allow_partitioned, LOCKMODE lockmode, const char *err_msg);
void lp_pg_attr_require_stage_kind_ex(Oid id, bool allow_temp, bool allow_partitioned, const char *err_msg);
void lp_pg_attr_require_stage_kind(Oid id, bool allow_temp, const char *err_msg);
void lp_pg_attr_require_rel_priv(Oid relid, AclMode mode);
void lp_pg_attr_series_invalid(void);
lp_id lp_pg_attr_series_root(PgSeriesBatch *batch, lp_id root);
void lp_pg_attr_ancestors(PgSeriesBatch *batch);
AttrNumber lp_pg_attr_require_attnum(Oid relid, const char *col, Oid expected_type, bool *type_ok);
int64 lp_pg_attr_read_int64_slot(TupleTableSlot *slot, AttrNumber att, Oid typ, bool *isnull);
double lp_pg_attr_read_float8_slot(TupleTableSlot *slot, AttrNumber att, Oid typ, bool *isnull);
void lp_pg_attr_cwl_key_pack(uint8_t key[49], const lp_id *c, const lp_id *w, bool has_lin, const lp_id *lin);
Oid lp_pg_attr_find_cwl_index(Relation rel, AttrNumber ac, AttrNumber aw, AttrNumber al, bool require_unique);
Oid lp_pg_attr_find_claim_btree_index(Relation rel, AttrNumber ac);
void lp_pg_attr_init_cwl_scankeys(ScanKeyData sk[3], Relation idx, Oid native_id,
                                  const lp_id *claim, const lp_id *witness, bool has_lin, const lp_id *lin);

void lp_pg_attr_writer_flush_inserts(PgRelWriter *w);
TupleTableSlot *lp_pg_attr_writer_acquire_insert_slot(PgRelWriter *w);
void lp_pg_attr_writer_commit_insert_slot(PgRelWriter *w);
void lp_pg_attr_writer_open(PgRelWriter *w, Oid relid, bool prepare_defaults);
void lp_pg_attr_writer_close(PgRelWriter *w);
void lp_pg_attr_writer_fill_unset_slot(PgRelWriter *w, TupleTableSlot *slot, const bool *assigned);
void lp_pg_attr_writer_fill_unset(PgRelWriter *w, const bool *assigned);
void lp_pg_attr_writer_insert_new_slot(PgRelWriter *w);
bool lp_pg_attr_row_matches(PgRelWriter *w,
                            void (*fill)(TupleTableSlot *, TupleTableSlot *, void *), void *ctx);
bool lp_pg_attr_writer_update_tid(PgRelWriter *w, ItemPointer tid,
                                  void (*fill_from_old)(TupleTableSlot *old_s, TupleTableSlot *new_s, void *ctx),
                                  void *ctx, bool need_old_row);
bool lp_pg_attr_writer_delete_tid(PgRelWriter *w, ItemPointer tid);

/* Series & consensus writers defined in attribution_series.c */
#define LP_PG_SEARCH_ARRAY_CHUNK 65536u
#define LP_PG_CONSENSUS_CHUNK_CLAIMS 65536u

typedef enum {
    PG_RIVALRY_ISOLATED   = 0,
    PG_RIVALRY_GROUP_ONLY = 1,
    PG_RIVALRY_EXPAND     = 2
} PgRivalryEvalMode;

typedef struct {
    int32 mode;
    uint32 side;
    uint8_t key[33]; /* [tag (1B), idA (16B), idB (16B)] */
} PgClaimSlotInfo;

void lp_pg_attr_prepare_rivalry_slots(lp_idmap *claims, lp_idmap *tiers, bool verify,
                                      PgRivalryEvalMode rmode, lp_idmap *out_claim_slots);
void lp_pg_attr_solve_rivalry_groups(const lp_id *ordered_claims, size_t nclaims,
                                     const size_t *entry_offs, const lp_series_entry *all_entries, size_t nentries,
                                     lp_idmap *claim_slots, lp_standing *standings_out, bool *present_out,
                                     lp_series_information **info_out, size_t **info_offs_out,
                                     MemoryContext alloc_ctx);

void lp_pg_attr_collect_stage_claims_masked(Oid relid, Oid native_id, uint16_t bucket_mask, uint16_t sub_mask,
                                            lp_idmap *claims, uint16_t *buckets_out);
void lp_pg_attr_collect_stage_claims(Oid relid, Oid native_id, lp_idmap *claims, uint16_t *buckets_out);
void lp_pg_attr_eval_series_ex(Oid pending_oid, Oid native_id, lp_idmap *claims, lp_idmap *tiers,
                               PgRivalryEvalMode rmode, bool keep_only_requested,
                               MemoryContext result_ctx, PgEvaluatedSeries *out);
void lp_pg_attr_eval_series_for_claims(Oid pending_oid, Oid native_id, lp_idmap *claims,
                                       MemoryContext result_ctx, PgEvaluatedSeries *out);
int64 lp_pg_attr_write_consensus_items(ConsensusWriteItem *items, size_t count, Oid native_id);
int64 lp_pg_attr_attest_stage_core(Oid pending_oid, Oid native_id, lp_idmap *claims, uint16_t buckets);
int64 lp_pg_attr_attest_tiered(Oid pending_oid, Oid native_id, lp_idmap *claims, uint16_t buckets, lp_idmap *tiers);
int64 lp_pg_attr_attest_tiered_ex(Oid pending_oid, Oid native_id, lp_idmap *claims, uint16_t buckets,
                                  lp_idmap *tiers, PgRivalryEvalMode rmode);
int64 lp_pg_attr_accumulate_series_core(Oid pending_oid, Oid delta_oid, Oid affected_oid, const char *caller_name);

/* Witness registration & slot writers defined in attribution_witness.c */
void lp_pg_attr_fill_attestation_slot(TupleTableSlot *old_s, TupleTableSlot *new_s, void *context);
int64 lp_pg_attr_upsert_witness_registrations(WitnessRegItem *regs, size_t n, Oid native_id);

/* Partitioned ID deletion and full descending-tier sweep helpers */
int64 lp_pg_attr_delete_ids_from_partitioned(const char *relname, const char *col, Oid native_id,
                                             const lp_id *ids, size_t n);
int64 lp_pg_attr_sweep_full_descending(Oid native_id);

#endif
