/* Internal shared types and cross-TU helpers for the partition-routed B-tree
 * primary index kernel and ID-addressed frontier reads (frontier_index*.c). */
#ifndef LAPLACE_PG_FRONTIER_INDEX_INTERNAL_H
#define LAPLACE_PG_FRONTIER_INDEX_INTERNAL_H

#include "pg_core.h"
#include "geo.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/htup_details.h"
#include "access/genam.h"
#include "access/itup.h"
#include "access/nbtree.h"
#include "access/skey.h"
#include "access/stratnum.h"
#include "access/tupconvert.h"
#include "access/visibilitymap.h"
#include "storage/bufmgr.h"
#include "storage/predicate.h"
#include "utils/fmgroids.h"
#include "catalog/namespace.h"
#include "laplace/consensus.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_class.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_opclass.h"
#include "catalog/pg_operator.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/partcache.h"
#include "utils/rel.h"
#include "utils/rls.h"
#include "utils/snapmgr.h"
#include "partitioning/partdesc.h"
#include "partitioning/partbounds.h"

typedef struct {
    lp_id id, lineage;
    double trust;
    bool present, has_lineage;
} WitnessPick;

Oid lp_pg_fi_find_unique_col_btree(Relation part, AttrNumber target_col);
typedef struct { size_t begin, end; } UniqueSpan;

/* On tier-partitioned paths the sorted search vector shrinks after each
 * partition. Spans still refer to the full, original request ordinals. */
typedef struct {
    const lp_id *ids;
    const size_t *positions;
    const UniqueSpan *spans;
    bool *matched;
    AttrNumber tier;
    int16 lower, upper;
} PgTierScatter;

static inline size_t lp_pg_fi_array_ids(void)
{
    return Min((MaxAllocSize - ARR_OVERHEAD_NONULLS(1)) / sizeof(lp_id), (size_t)65536u);
}

void lp_pg_fi_read_ahead(Relation index, const PresenceKey *keys, const lp_id *ids, size_t count);
void lp_pg_fi_batch_bitmap(Relation table, Relation index, Snapshot snap, Oid native_id,
                           AttrNumber attr, PresenceKey *keys, size_t count, PgTierScatter *tiers,
                           TupleConversionMap *conversion, TupleTableSlot *projected,
                           TupleTableSlot *slot, NativeKeyVisit visit, void *context, const bool *done,
                           const ScanKeyData *second);
int lp_pg_fi_presence_order(const void *a, const void *b);
int lp_pg_fi_cmp_lp_id(const void *a, const void *b);
void lp_pg_fi_indexed_keys_until(Relation parent, const char *column, PresenceKey *keys, size_t count,
                                 NativeKeyVisit visit, void *context, const bool *done, bool presence_only);
void lp_pg_fi_presence_visit(TupleTableSlot *slot, const PresenceKey *key, void *context);
typedef struct { lp_mask256 required, forbidden; } PgTierMasks;
void lp_pg_fi_match_tiers(Relation parent, const char *column, PresenceKey *keys, size_t count,
                          int16 min_tier, int16 max_tier, int16 *tiers, const PgTierMasks *masks);
void lp_pg_fi_entity_rows(Relation parent, const char *column, PresenceKey *keys, size_t count,
                          int16 *tiers, NativeKeyVisit visit, void *context);

#endif
