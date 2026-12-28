/* Shared MVCC-visible predicate projection for both relation bands and
 * constrained claims. Returning false discards the entire tentative set. */
#include "frontier_gin_internal.h"
#include "access/visibilitymap.h"
#include "catalog/partition.h"
#include "storage/bufmgr.h"
#include "storage/predicate.h"

/* Probe exactly the requested predicate keys. The partial index restricts
 * kind and arity. A visibility map miss still requires the heap check. */
static bool scan_partition(Relation table, Oid parent_index, const lp_idmap *predicates,
                           int tier_filter, lp_pg_predicate_visit visit, void *context)
{
    Oid oid = index_get_partition(table,parent_index);
    if (!OidIsValid(oid))
        ereport(ERROR,(errmsg("missing physicality_predicates partition for %s",RelationGetRelationName(table))));
    Relation index = index_open(oid,AccessShareLock);
    if (!index->rd_index->indisvalid || !index->rd_index->indisready ||
        index->rd_index->indnkeyatts!=3 || index->rd_index->indkey.values[0]!=0 ||
        index->rd_index->indkey.values[1]!=get_attnum(RelationGetRelid(table),"entity") ||
        index->rd_index->indkey.values[2]!=get_attnum(RelationGetRelid(table),"tier"))
        ereport(ERROR,(errmsg("invalid physicality_predicates on %s",RelationGetRelationName(table))));
    Oid type = index->rd_opcintype[0];
    Oid equal = get_opfamily_member(index->rd_opfamily[0],type,type,BTEqualStrategyNumber);
    if (!OidIsValid(equal)) ereport(ERROR,(errmsg("predicate key has no B-tree equality operator")));
    Snapshot snap = GetActiveSnapshot();
    IndexScanDesc scan = index_beginscan(table,index,snap,NULL,1,0);
    scan->xs_want_itup = true;
    TupleTableSlot *slot = table_slot_create(table,NULL);
    /* Adjacent claim keys can point anywhere in the heap. Pin VM pages,
     * never visibility decisions. PG rechecks the mapping and flag per TID. */
    const uint32 span = (BLCKSZ - MAXALIGN(SizeOfPageHeaderData)) * (8 / BITS_PER_HEAPBLOCK);
    uint32 pins = 1 + RelationGetNumberOfBlocks(table) / span;
    LimitAdditionalPins(&pins);
    pins = Max(pins, 1u);
    Buffer *vm = palloc0_array(Buffer, pins);
    bool complete = true;
    for (size_t i=0; complete && i<lp_idmap_count(predicates); i++) {
        ScanKeyData key;
        const lp_id *pred = lp_idmap_key(predicates,i);
        ScanKeyInit(&key,1,BTEqualStrategyNumber,get_opcode(equal),PointerGetDatum(pred));
        index_rescan(scan,&key,1,NULL,0);
        ItemPointer tid;
        while ((tid=index_getnext_tid(scan,ForwardScanDirection))!=NULL) {
            CHECK_FOR_INTERRUPTS();
            if (scan->xs_recheck || !scan->xs_itup)
                ereport(ERROR,(errmsg("predicate index did not supply an exact index tuple")));
            bool missing;
            if (tier_filter>=0) {
                Datum tier=index_getattr(scan->xs_itup,3,scan->xs_itupdesc,&missing);
                if (missing || DatumGetInt16(tier)!=tier_filter) continue;
            }
            BlockNumber block=ItemPointerGetBlockNumber(tid);
            if (VM_ALL_VISIBLE(table,block,&vm[(block/span)%pins])) {
                PredicateLockPage(table,block,snap);
            } else {
                if (!index_fetch_heap(scan,slot)) continue;
                ExecClearTuple(slot);
            }
            Datum id=index_getattr(scan->xs_itup,2,scan->xs_itupdesc,&missing);
            if (missing) ereport(ERROR,(errmsg("null predicate index entity")));
            if (!visit(i,(const lp_id *)DatumGetPointer(id),context)) {
                complete = false;
                break;
            }
        }
    }
    for (uint32 i=0; i<pins; i++) if (BufferIsValid(vm[i])) ReleaseBuffer(vm[i]);
    pfree(vm);
    ExecDropSingleTupleTableSlot(slot);
    index_endscan(scan);
    index_close(index,AccessShareLock);
    return complete;
}

bool lp_pg_scan_predicates(const lp_idmap *predicates, int tier_filter,
                           lp_pg_predicate_visit visit, void *context)
{
    Oid idx = get_relname_relid("physicality_predicates",lp_pg_schema());
    if (!OidIsValid(idx))
        ereport(ERROR,(errmsg("missing physicality_predicates, reconcile the extension")));
    const Oid *parts = NULL;
    int n = lp_pg_canonical_partitions("physicality",&parts,NULL,NULL,NULL);
    for (int p=0; p<n; p++) {
        Relation table = table_open(parts[p],AccessShareLock);
        bool complete = scan_partition(table,idx,predicates,tier_filter,visit,context);
        table_close(table,NoLock);
        if (!complete) return false;
    }
    return true;
}
