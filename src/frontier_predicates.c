/* Shared MVCC-visible predicate projection for both relation bands and
 * constrained claims. Returning false discards the entire tentative set. */
#include "frontier_gin_internal.h"
#include "frontier_visibility.h"
#include "catalog/partition.h"
#include "storage/bufmgr.h"
#include "storage/predicate.h"

static Oid predicate_equality(Relation index, int column)
{
    Oid type=index->rd_opcintype[column];
    Oid equal=get_opfamily_member(index->rd_opfamily[column],type,type,BTEqualStrategyNumber);
    if (!OidIsValid(equal)) ereport(ERROR,(errmsg("predicate key has no B-tree equality operator")));
    return get_opcode(equal);
}

/* Compact posting pages can nominate a claim but cannot prove it. The
 * original scan holds both relation locks through this snapshot. Use the
 * same partial index and full keys, and recheck the tier on the visible row. */
bool lp_pg_predicate_contains(const PgPredicateRun *run, const lp_id *claim)
{
    Relation table=table_open(run->table,NoLock);
    Relation index=index_open(run->index,NoLock);
    ScanKeyData keys[2];
    ScanKeyInit(keys,1,BTEqualStrategyNumber,predicate_equality(index,0),PointerGetDatum(&run->predicate));
    ScanKeyInit(keys+1,2,BTEqualStrategyNumber,predicate_equality(index,1),PointerGetDatum(claim));
    IndexScanDesc scan=index_beginscan(table,index,GetActiveSnapshot(),NULL,2,0);
    index_rescan(scan,keys,2,NULL,0);
    TupleTableSlot *slot=table_slot_create(table,NULL);
    bool found=false;
    while (index_getnext_slot(scan,ForwardScanDirection,slot)) {
        CHECK_FOR_INTERRUPTS();
        if (scan->xs_recheck)
            ereport(ERROR,(errmsg("predicate index did not supply an exact key")));
        if (run->tier<0) { found=true; break; }
        bool missing;
        Datum tier=slot_getattr(slot,index->rd_index->indkey.values[2],&missing);
        if (!missing && DatumGetInt16(tier)==run->tier) { found=true; break; }
        ExecClearTuple(slot);
    }
    ExecDropSingleTupleTableSlot(slot);
    index_endscan(scan);
    index_close(index,NoLock);
    table_close(table,NoLock);
    return found;
}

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
    Oid equal = predicate_equality(index,0);
    Snapshot snap = GetActiveSnapshot();
    IndexScanDesc scan = index_beginscan(table,index,snap,NULL,1,0);
    scan->xs_want_itup = true;
    TupleTableSlot *slot = table_slot_create(table,NULL);
    /* Adjacent claim keys can point anywhere in the heap. Pin VM pages,
     * never visibility decisions. PG rechecks the mapping and flag per TID. */
    PgVisibilityPins vm=lp_pg_vm_pins(table,true);
    bool complete = true;
    for (size_t i=0; complete && i<lp_idmap_count(predicates); i++) {
        ScanKeyData key;
        const lp_id *pred = lp_idmap_key(predicates,i);
        PgPredicateRun run={RelationGetRelid(table),oid,i,*pred,tier_filter};
        ScanKeyInit(&key,1,BTEqualStrategyNumber,equal,PointerGetDatum(pred));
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
            if (lp_pg_vm_visible(table,block,&vm)) {
                PredicateLockPage(table,block,snap);
            } else {
                if (!index_fetch_heap(scan,slot)) continue;
                ExecClearTuple(slot);
            }
            Datum id=index_getattr(scan->xs_itup,2,scan->xs_itupdesc,&missing);
            if (missing) ereport(ERROR,(errmsg("null predicate index entity")));
            if (!visit(&run,(const lp_id *)DatumGetPointer(id),context)) {
                complete = false;
                break;
            }
        }
    }
    lp_pg_vm_end(&vm);
    ExecDropSingleTupleTableSlot(slot);
    index_endscan(scan);
    index_close(index,NoLock);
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
