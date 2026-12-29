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

static const char *read_field(StringInfo input, int column, int32 *length)
{
    int32 len = (int32)pq_getmsgint(input, 4);
    *length = len;
    if (len == -1) return NULL;
    if (len < 0 || len > input->len - input->cursor)
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("invalid publication field length at column %d", column)));
    return pq_getmsgbytes(input, len);
}

/* Include known entities pruned by the client, self-registrations and
 * stand-alone claims in the same lock order as bulk merge. The first
 * column of each stream is its target key. Observation column 2 is a
 * witness, which may also require registration. No writes precede these
 * locks and the reader snapshot is taken only after the last wait. */
static void lock_targets(bytea *const streams[4])
{
    const int counts[] = {5,5,3,10};
    bool used[256] = {false};
    for (int i = 0; i < 4; i++) {
        StringInfoData input;
        initReadOnlyStringInfo(&input, VARDATA_ANY(streams[i]), VARSIZE_ANY_EXHDR(streams[i]));
        while (input.cursor < input.len) {
            CHECK_FOR_INTERRUPTS();
            int n = pq_getmsgint(&input, 2);
            if (n != counts[i])
                ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                                errmsg("publication stream %d has %d fields, expected %d", i+1, n, counts[i])));
            for (int col = 0; col < n; col++) {
                int32 length;
                const char *value = read_field(&input, col+1, &length);
                if (col == 0 || (i == 3 && col == 1)) {
                    if (!value || length != sizeof(lp_id))
                        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                                        errmsg("invalid publication target")));
                    used[(uint8)value[0]] = true;
                }
            }
        }
    }
    for (int b = 0; b < (int)lengthof(used); b++)
        if (used[b])
            DirectFunctionCall2(pg_advisory_xact_lock_int4, Int32GetDatum(1279348804), Int32GetDatum(b));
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
        int32 len;
        const char *data = read_field(&r->input, i+1, &len);
        slot->tts_isnull[i] = data == NULL;
        if (!data) continue;
        StringInfoData field;
        initStringInfoExt(&field, len + 1);
        appendBinaryStringInfo(&field, data, len);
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
    bytea *streams[4];
    for (int i = 0; i < (int)lengthof(streams); i++) streams[i] = PG_GETARG_BYTEA_PP(i);
    /* Use the same lock order as forget and both sweep kernels. Concurrent
     * publishers share this lock. Reject a stale prune before writing. */
    if (PG_NARGS()==5) {
        DirectFunctionCall2(pg_advisory_xact_lock_shared_int4,Int32GetDatum(1279348803),Int32GetDatum(-2));
        PushActiveSnapshot(GetLatestSnapshot());
        int64 epoch=lp_pg_publication_epoch();
        PopActiveSnapshot();
        if (epoch!=PG_GETARG_INT64(4))
            ereport(ERROR,(errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
                           errmsg("physicality changed during publication, rebuild the presence frontier")));
    }
    lock_targets(streams);
    PushActiveSnapshot(GetLatestSnapshot());
    lp_batch_merge(streams[0], streams[1], &result);
    PopActiveSnapshot();
    PushActiveSnapshot(GetLatestSnapshot());
    lp_batch_witnesses(streams[2]);
    PopActiveSnapshot();
    PushActiveSnapshot(GetLatestSnapshot());
    lp_batch_testimony(streams[3], &result);
    PopActiveSnapshot();
    Datum vals[] = { Int64GetDatum(result.entities), Int64GetDatum(result.paths),
                     Int64GetDatum(result.updated), Int64GetDatum(result.admitted),
                     Int64GetDatum(result.standings) };
    bool nulls[5] = {false};
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(BlessTupleDesc(desc), vals, nulls)));
}
