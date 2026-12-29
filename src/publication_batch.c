#include "attribution_internal.h"
#include "publication_batch.h"
#include "libpq/pqformat.h"

typedef struct {
    FmgrInfo receive;
    Oid param;
} ColumnReceiver;

struct LpBatchReader {
    StringInfoData input;
    TupleTableSlot *slot;
    MemoryContext row;
    ColumnReceiver columns[FLEXIBLE_ARRAY_MEMBER];
};

LpBatchReader *lp_batch_open(bytea *payload, int n, const Oid *types)
{
    LpBatchReader *r = palloc0(offsetof(LpBatchReader, columns) + n * sizeof(ColumnReceiver));
    initReadOnlyStringInfo(&r->input, VARDATA_ANY(payload), VARSIZE_ANY_EXHDR(payload));
    TupleDesc desc = CreateTemplateTupleDesc(n);
    for (int i = 0; i < n; i++) {
        Oid receiver;
        TupleDescInitEntry(desc, i + 1, NULL, types[i], -1, 0);
        getTypeBinaryInputInfo(types[i], &receiver, &r->columns[i].param);
        fmgr_info(receiver, &r->columns[i].receive);
    }
    r->slot = MakeSingleTupleTableSlot(desc, &TTSOpsVirtual);
    r->row = AllocSetContextCreate(CurrentMemoryContext, "Publication row", ALLOCSET_SMALL_SIZES);
    return r;
}

TupleTableSlot *lp_batch_slot(LpBatchReader *reader)
{
    return reader->slot;
}

bool lp_batch_next(LpBatchReader *r)
{
    TupleTableSlot *slot = r->slot;
    ExecClearTuple(slot);
    MemoryContextReset(r->row);
    if (!(r->input.len - r->input.cursor)) return false;
    int n = pq_getmsgint(&r->input, 2);
    if (n != slot->tts_tupleDescriptor->natts)
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("publication row has %d fields, expected %d", n, slot->tts_tupleDescriptor->natts)));
    MemoryContext old = MemoryContextSwitchTo(r->row);
    for (int i = 0; i < n; i++) {
        int32 len = (int32)pq_getmsgint(&r->input, 4);
        slot->tts_isnull[i] = (len == -1);
        if (len == -1) continue;
        if (len < 0 || len > (r->input.len - r->input.cursor))
            ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                            errmsg("invalid publication field length at column %d", i + 1)));
        StringInfoData field;
        initStringInfoExt(&field, len + 1);
        appendBinaryStringInfo(&field, pq_getmsgbytes(&r->input, len), len);
        ColumnReceiver *c = &r->columns[i];
        slot->tts_values[i] = ReceiveFunctionCall(&c->receive, &field, c->param, -1);
        pq_getmsgend(&field);
    }
    MemoryContextSwitchTo(old);
    ExecStoreVirtualTuple(slot);
    return true;
}

void lp_batch_close(LpBatchReader *r)
{
    TupleDesc desc = r->slot->tts_tupleDescriptor;
    ExecDropSingleTupleTableSlot(r->slot);
    FreeTupleDesc(desc);
    MemoryContextDelete(r->row);
    pfree(r);
}

PG_FUNCTION_INFO_V1(laplace_publish_batch);
Datum laplace_publish_batch(PG_FUNCTION_ARGS)
{
    TupleDesc desc;
    if (get_call_result_type(fcinfo, NULL, &desc) != TYPEFUNC_COMPOSITE || desc->natts != 5)
        ereport(ERROR, (errmsg("laplace_publish_batch requires five counters")));
    if (IsolationUsesXactSnapshot())
        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                        errmsg("laplace_publish_batch requires READ COMMITTED for post-lock visibility")));
    LpBatchResult result = {0};
    lp_batch_merge(PG_GETARG_BYTEA_PP(0), PG_GETARG_BYTEA_PP(1), &result);
    PushActiveSnapshot(GetLatestSnapshot());
    lp_batch_witnesses(PG_GETARG_BYTEA_PP(2));
    PopActiveSnapshot();
    PushActiveSnapshot(GetLatestSnapshot());
    lp_batch_testimony(PG_GETARG_BYTEA_PP(3), &result);
    PopActiveSnapshot();
    Datum vals[] = { Int64GetDatum(result.entities), Int64GetDatum(result.paths),
                     Int64GetDatum(result.updated), Int64GetDatum(result.admitted),
                     Int64GetDatum(result.standings) };
    bool nulls[5] = {false};
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(BlessTupleDesc(desc), vals, nulls)));
}
