/* Internal shared types and cross-TU helpers for stage enrichment,
 * stage merge, load leases, diagnostics, and GIN pending-list maintenance. */
#ifndef LAPLACE_PG_ENRICHMENT_INTERNAL_H
#define LAPLACE_PG_ENRICHMENT_INTERNAL_H

#include "pg_core.h"
#include "geo.h"
#include "laplace/highway.h"
#include "access/genam.h"
#include "access/gin.h"
#include "access/gin_private.h"
#include "access/heapam.h"
#include "access/htup_details.h"
#include "access/nbtree.h"
#include "access/skey.h"
#include "access/stratnum.h"
#include "access/table.h"
#include "access/xact.h"
#include "catalog/dependency.h"
#include "catalog/index.h"
#include "catalog/namespace.h"
#include "catalog/objectaddress.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_class.h"
#include "catalog/pg_description.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_namespace.h"
#include "catalog/pg_type_d.h"
#include "commands/comment.h"
#include "commands/extension.h"
#include "commands/tablecmds.h"
#include "executor/executor.h"
#include "nodes/makefuncs.h"
#include "partitioning/partdesc.h"
#include "storage/lmgr.h"
#include "storage/lock.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/partcache.h"
#include "utils/rel.h"
#include "utils/rls.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include <ctype.h>
#include <limits.h>
#include <string.h>

typedef struct {
    Oid partition;
    lp_id id;
    int64 index;
} EnrichmentKey;

typedef struct {
    lp_id id;
    Oid partition;
    int16 tier;
    lp_mask256 mask;
    bool carrier_null, hilbert_null;
    Datum carrier;
    int64 hilbert;
} StageEnrichRow;

int lp_pg_enr_oid_cmp(const void *a, const void *b);
bool lp_pg_enr_stage_is_private_unlogged(Relation rel, bool allow_temp);
void lp_pg_enr_require_table_or_col_acl(Oid relid, AclMode mode, const char *const *cols, int ncols);
int lp_pg_enr_stage_enrich_cmp(const void *a, const void *b);
Oid lp_pg_enr_find_partition_pk(int nparts, const Oid *parts, const Oid *pks, Relation part, Oid partOid);
bool lp_pg_enr_canonical_is_by_tier(Oid target, PartitionKey pkey);
Oid lp_pg_enr_route_canonical_partition(Oid target, PartitionKey pkey, PartitionDesc pdesc,
                                        const lp_id *id, int16 tier);
uint64 lp_pg_enr_enrich_partition_rows(Oid partOid, Oid pkOid, Oid idtype, bool paths, bool check_compat,
                                       bool update_path_acl_checked, Oid parent_target,
                                       const StageEnrichRow *rows, size_t n, Snapshot snap, bool *touched,
                                       size_t *matched_unique);
int64 lp_pg_enr_clean_partition_oid_list(const Oid *part_oids, int n, bool over_limit_only);

#endif
