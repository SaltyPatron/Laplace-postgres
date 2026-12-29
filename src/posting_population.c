/* Exact MVCC normalization for posting frequencies. One additive counter
 * per backend slot avoids a global writer lock. Rows contain no identities,
 * claims, testimony or paths. Inserts and sweeps commit their delta in the
 * same transaction, so old snapshots retain the matching population. */
#include "attribution_internal.h"
#include "catalog/partition.h"
#include "commands/trigger.h"
#include "storage/procnumber.h"
#include "utils/tuplestore.h"
#include "utils/fmgroids.h"
#include "common/int.h"

static Oid population_relation(void)
{
    Oid oid=lp_pg_relation("laplace_posting_population");
    if (get_atttype(oid,1)!=INT4OID || get_atttype(oid,2)!=INT8OID ||
        get_atttype(oid,3)!=InvalidOid)
        elog(ERROR,"invalid Laplace posting population layout");
    return oid;
}

static int64 read_counter(TupleTableSlot *slot)
{
    bool null;
    Datum value=slot_getattr(slot,2,&null);
    if (null) elog(ERROR,"null Laplace posting population");
    return DatumGetInt64(value);
}

static int64 population(bool removals)
{
    Relation rel=table_open(population_relation(),AccessShareLock);
    TableScanDesc scan=table_beginscan(rel,GetActiveSnapshot(),0,NULL);
    TupleTableSlot *slot=table_slot_create(rel,NULL);
    int64 count=0;
    bool initialized=false;
    while (table_scan_getnextslot(scan,ForwardScanDirection,slot)) {
        bool null;
        int32 writer=DatumGetInt32(slot_getattr(slot,1,&null));
        if (writer==-1) initialized=true;
        if (removals && writer>=-1) continue;
        if (pg_add_s64_overflow(count,read_counter(slot),&count))
            elog(ERROR,"Laplace posting population overflow");
    }
    ExecDropSingleTupleTableSlot(slot);
    table_endscan(scan);
    table_close(rel,AccessShareLock);
    if (removals && pg_sub_s64_overflow(0,count,&count)) elog(ERROR,"posting removals overflow");
    if (!initialized || count<0) elog(ERROR,"invalid Laplace posting population, reconcile the extension");
    return count;
}

int64 lp_pg_posting_population(void){ return population(false); }

/* Only deletions can invalidate a positive presence proof. The counter is
 * monotone even when a delete and an insert leave the same total. */
int64 lp_pg_publication_epoch(void){ return population(true); }
PG_FUNCTION_INFO_V1(laplace_publication_epoch);
Datum laplace_publication_epoch(PG_FUNCTION_ARGS)
{
    lp_pg_attr_require_rel_priv(lp_pg_relation("physicality"),ACL_SELECT);
    PG_RETURN_INT64(lp_pg_publication_epoch());
}

static int32 writer_slot(int64 delta)
{
    return delta<0 ? -2-MyProcNumber : MyProcNumber;
}

static void fill_counter(TupleTableSlot *old,TupleTableSlot *slot,void *ctx)
{
    (void)old;
    ExecClearTuple(slot);
    slot->tts_isnull[0]=slot->tts_isnull[1]=false;
    slot->tts_values[0]=Int32GetDatum(writer_slot(*(int64 *)ctx));
    slot->tts_values[1]=Int64GetDatum(*(int64 *)ctx);
    ExecStoreVirtualTuple(slot);
}

void lp_pg_posting_delta(int64 delta)
{
    if (!delta) return;
    /* A batch may merge or sweep multiple partitions in one command. */
    CommandCounterIncrement();
    PgRelWriter w;
    lp_pg_attr_writer_open(&w,population_relation(),false);
    ScanKeyData key;
    ScanKeyInit(&key,1,BTEqualStrategyNumber,F_INT4EQ,Int32GetDatum(writer_slot(delta)));
    TableScanDesc scan=table_beginscan(w.rel,SnapshotSelf,1,&key);
    bool found=table_scan_getnextslot(scan,ForwardScanDirection,w.old_slot);
    ItemPointerData tid;
    if (found) {
        tid=w.old_slot->tts_tid;
        if (pg_add_s64_overflow(delta,read_counter(w.old_slot),&delta))
            elog(ERROR,"Laplace posting counter overflow");
    }
    table_endscan(scan);
    if (found) {
        if (!lp_pg_attr_writer_update_tid(&w,&tid,fill_counter,&delta,false))
            elog(ERROR,"cannot update Laplace posting population");
    } else {
        fill_counter(NULL,w.new_slot,&delta);
        lp_pg_attr_writer_insert_new_slot(&w);
    }
    lp_pg_attr_writer_close(&w);
}

/* Direct INSERT/COPY and DELETE produce transition tables. The native bulk
 * writer bypasses executor triggers and reports its accepted row count once.
 * TRUNCATE fires on every affected leaf, even when issued on the parent. */
PG_FUNCTION_INFO_V1(laplace_track_posting_population);
Datum laplace_track_posting_population(PG_FUNCTION_ARGS)
{
    if (!CALLED_AS_TRIGGER(fcinfo)) elog(ERROR,"posting population requires a trigger");
    TriggerData *td=(TriggerData *)fcinfo->context;
    Relation rel=td->tg_relation;
    Oid parent=lp_pg_relation("physicality");
    if (RelationGetRelid(rel)!=parent &&
        (!rel->rd_rel->relispartition || get_partition_parent(RelationGetRelid(rel),false)!=parent))
        elog(ERROR,"invalid Laplace posting population trigger target");
    TriggerEvent event=td->tg_event;
    if (TRIGGER_FIRED_BY_UPDATE(event) && TRIGGER_FIRED_AFTER(event) && td->tg_oldtable) {
        /* Direct SQL may replace a key or move a row between partitions. */
        int64 changed=tuplestore_tuple_count(td->tg_oldtable);
        lp_pg_posting_delta(-changed);
        lp_pg_posting_delta(changed);
    } else if (TRIGGER_FIRED_BY_TRUNCATE(event) && TRIGGER_FIRED_BEFORE(event) &&
        RelationGetRelid(rel)!=parent) {
        TableScanDesc scan=table_beginscan(rel,SnapshotSelf,0,NULL);
        TupleTableSlot *slot=table_slot_create(rel,NULL);
        int64 n=0;
        while (table_scan_getnextslot(scan,ForwardScanDirection,slot)) {
            CHECK_FOR_INTERRUPTS();
            n++;
        }
        ExecDropSingleTupleTableSlot(slot);
        table_endscan(scan);
        lp_pg_posting_delta(-n);
    } else if (TRIGGER_FIRED_AFTER(event) && TRIGGER_FIRED_BY_INSERT(event) && td->tg_newtable)
        lp_pg_posting_delta(tuplestore_tuple_count(td->tg_newtable));
    else if (TRIGGER_FIRED_AFTER(event) && TRIGGER_FIRED_BY_DELETE(event) && td->tg_oldtable)
        lp_pg_posting_delta(-tuplestore_tuple_count(td->tg_oldtable));
    else elog(ERROR,"invalid Laplace posting population trigger event");
    PG_RETURN_POINTER(NULL);
}
